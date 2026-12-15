// A fused int8 GEMM + bias on both Iris Shuttle tiles (harts 0 and 1) at once,
// each on its own VME outer-product unit:
//
//   C[m][n] = bias[n] + sum_k At[k][m] * B[k][n]      (signed int8 x int8 -> int32)
//
// The kernel is vme_gemm_2x1_kbias_pk_u2 from saturn-vectors'
// benchmarks/vme-fused-gemm-transpose-dbuf. It folds the bias into the matmul
// as an extra k-step and packs A^T so that one vl8re8.v loads a k-step. Its
// operands are double-buffered by step parity, and each block is read out of
// one tile pair while the next block accumulates in the other. On a
// VLEN=256/DLEN=128 Shuttle (Iris's vector shape) with A^T and B in the TCM and
// M = N = 128, it was the fastest variant at every K from 32 to 224 except
// 128. At K = 16, 128 and 256 it was within 1.5% of the fastest. It is copied
// below with two changes: its two globals (the packed A^T and the bias digit
// rows) are arguments, so each hart can point them at its own TCM, and the
// packed A^T's size follows K. -DPK_U=1 or -DPK_U=4 builds the u1 or u4
// variant instead.
//
// The work is split by rows of C: hart h computes rows [h*M/2, (h+1)*M/2)
// across all N columns. Each hart keeps everything its kernel touches in its
// own tile's 128 KB TCM: its rows of the packed A^T, a copy of B, the bias
// digit rows and its rows of C. Tile h's TCM is at 0x70000000 + h * 128 KB,
// and a tile's accesses to its own TCM stay inside the tile, so the two cores
// share nothing while they run. -DGEMM_IN_DRAM puts each hart's buffers in
// DRAM instead.
//
// Hart 0 first runs the whole GEMM alone while hart 1 waits. Then both harts
// run their halves at once. Each timed call follows a warm-up call, as in the
// benchmark, and ends with a fence, so it includes the vector unit's last
// stores. The two-core time is measured on hart 0, from releasing hart 1 to
// seeing it finish, so it includes both handoffs. Every element of both
// results is checked against a plain RVV reference; each hart checks its own
// rows. Hart 0 prints the cycle counts and the speedup.
//
// Hart 2 (Rocket) parks in wfi. Hart 0 runs main() and is the only hart that
// prints or exits. Hart 1 enters __main() (libgloss-htif's secondary-hart
// entry). Every wait is bounded, so a hang becomes a nonzero exit.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include <riscv_vector.h>
#include "vme_gemm.h"

#define NWORKERS 2            // harts 0 and 1, the Shuttle tiles
#define MARCHID_SHUTTLE 34

#ifndef M_BLOCKS
#define M_BLOCKS 2            // M = M_BLOCKS * 2 * TE, split evenly over the harts
#endif
#ifndef N_BLOCKS
#define N_BLOCKS 2            // N = N_BLOCKS * 2 * TE
#endif
#ifndef K_DIM
#define K_DIM 64
#endif
#ifndef MAX_TE
#define MAX_TE 32             // Iris: VLEN = 256
#endif
#ifndef PK_U
#define PK_U 2                // readout row pairs per slot: the kernel's u1/u2/u4
#endif
#define MAX_M (M_BLOCKS * 2 * MAX_TE)
#define MAX_N (N_BLOCKS * 2 * MAX_TE)

#if M_BLOCKS % NWORKERS
#error "M_BLOCKS must split evenly over the harts"
#endif
#if PK_U != 1 && PK_U != 2 && PK_U != 4
#error "PK_U must be 1, 2 or 4"
#endif

// IrisConfig's shuttle WithTCM: 128 KB per tile, tile h's at TCM_BASE + h * TCM_SIZE
#define TCM_BASE 0x70000000ul
#define TCM_SIZE (128ul << 10)

#define TIMEOUT_CYCLES 5000000ull
#define LINE __attribute__((aligned(64)))
#define NOINLINE __attribute__((noinline))

// ---------------------------------------------------------------------------
// The kernel, from vme-fused-gemm-transpose-dbuf (see there for the design).

// Matrix type tracking, so a type is only re-established when it changed:
// CFG_MV is e32w1 (tile moves), 1..4 is e8w4 with that tk, and CFG_NONE is
// unknown (kernel entry).
#define CFG_NONE (-1)
#define CFG_MV   0

static inline void cfg_mm(int* cfg, size_t te, size_t kk) {
  if (*cfg <= CFG_MV) {
    // altfmt=1 makes B's sf.mm.s.s read signed (plain e8w4 leaves B unsigned)
    vme_vsettnt_e8w4_alt(te);
    vme_vsettm(te);
    vme_vsettk(kk);
  } else if (*cfg != (int)kk) {
    vme_vsettk(kk);
  }
  *cfg = (int)kk;
}

static inline void cfg_mv(int* cfg, size_t te) {
  if (*cfg != CFG_MV) vme_vsettnt_e32w1(te);
  *cfg = CFG_MV;
}

// The block being read out: rows r of its upper and lower tiles go out in
// step, to C rows m0 + r and m0 + te + r
typedef struct {
  uint32_t* dstu;  // C row of the upper tile's next row
  uint32_t* dstl;  // C row of the lower tile's next row
  size_t tssu;     // their TSS
  size_t tssl;
  size_t left;     // rows per tile still to read out (0: done)
} drain2_t;

static inline void drain2_start(drain2_t* d, uint32_t* c, size_t tile, size_t te, size_t N) {
  d->dstu = c;
  d->dstl = c + te * N;
  d->tssu = vme_tss(tile, VME_TSS_ROW, 0);
  d->tssl = vme_tss(tile + 1, VME_TSS_ROW, 0);
  d->left = te;
}

// (under e32w1) n more rows of one tile, two at a time into v24 and v28, an
// odd last one alone
static inline __attribute__((always_inline)) void drain_tile2(uint32_t** dst, size_t* tss, size_t n, size_t N) {
  for (size_t i = 0; i + 1 < n; i += 2) {
    VME_VTMV_V_T(24, *tss);
    VME_VTMV_V_T(28, *tss + 1);
    asm volatile("vse32.v v24, (%0)" : : "r"(*dst) : "memory");
    asm volatile("vse32.v v28, (%0)" : : "r"(*dst + N) : "memory");
    *tss += 2;
    *dst += 2 * N;
  }
  if (n & 1) {
    VME_VTMV_V_T(24, *tss);
    asm volatile("vse32.v v24, (%0)" : : "r"(*dst) : "memory");
    *tss += 1;
    *dst += N;
  }
}

static inline __attribute__((always_inline)) void drain2_rest(drain2_t* d, size_t N) {
  drain_tile2(&d->dstu, &d->tssu, d->left, N);
  drain_tile2(&d->dstl, &d->tssl, d->left, N);
  d->left = 0;
}

// sf.msetmtypei (sf.msetmtype with the type in the immediate, so no registers):
// e32w1 for the readout, e8w4 with altfmt (B signed) for sf.mm
#define VME_MSETMTYPEI_E32W1 "0x88407057 | (1 << 15) | (2 << 23)"
#define VME_MSETMTYPEI_E8W4A "0x88407057 | (3 << 15) | (1 << 28)"

// The bias step: A rows (1, 1, -128, -128), the same for every tile row, and
// B rows d0..d3 with bias[n] = d0 + d1 - 128 (d2 + d3), all int8, through the
// same signed sf.mm as the K loop. bias must be in [-32768, 32767].
// bias_digits splits bias[0..N) into those B rows (bd[j*N + n]): with
// s = min(-floor(x/128), 254) and r = x + 128 s (both in [-256, 254]),
// d0 + d1 = r and d2 + d3 = s, halved.
static void bias_digits(int8_t* bd, const int32_t* bias, size_t N) {
  for (size_t n = 0, vl; n < N; n += vl) {
    vl = __riscv_vsetvl_e32m4(N - n);
    vint32m4_t x = __riscv_vle32_v_i32m4(bias + n, vl);
    vint32m4_t s = __riscv_vmin_vx_i32m4(__riscv_vneg_v_i32m4(__riscv_vsra_vx_i32m4(x, 7, vl), vl), 254, vl);
    vint32m4_t r = __riscv_vadd_vv_i32m4(x, __riscv_vsll_vx_i32m4(s, 7, vl), vl);
    vint32m4_t d0 = __riscv_vsra_vx_i32m4(r, 1, vl);
    vint32m4_t d2 = __riscv_vsra_vx_i32m4(s, 1, vl);
#define VME_STORE_DIGITS(row, v) \
    __riscv_vse8_v_i8m1(bd + (row) * N + n, __riscv_vncvt_x_x_w_i8m1(__riscv_vncvt_x_x_w_i16m2((v), vl), vl), vl)
    VME_STORE_DIGITS(0, d0);
    VME_STORE_DIGITS(1, __riscv_vsub_vv_i32m4(r, d0, vl));
    VME_STORE_DIGITS(2, d2);
    VME_STORE_DIGITS(3, __riscv_vsub_vv_i32m4(s, d2, vl));
#undef VME_STORE_DIGITS
  }
}

// Packed A^T: per m-block of 2te rows, `steps` = K/4 + 1 steps of 8te bytes,
// the bias step's constant rows first, then each k-step's 4 rows of both
// tiles, so one vl8re8.v loads a step: the upper tile's rows into the even
// registers of the group, the lower tile's into the odd ones (so te must be
// VLEN/8). Packs `rows` rows of A^T starting at `at` (leading dimension lda).
static size_t pk_steps(size_t K) { return (K + 3) / 4 + 1; }

static void pack_a(uint8_t* pk, const uint8_t* at, size_t lda, size_t rows, size_t K, size_t te) {
  size_t steps = pk_steps(K), step = 8 * te;
  for (size_t m0 = 0; m0 < rows; m0 += 2 * te) {
    uint8_t* blk = pk + (m0 / (2 * te)) * steps * step;
    for (size_t i = 0, vl; i < 4 * te; i += vl) {
      vl = __riscv_vsetvl_e8m8(4 * te - i);
      __riscv_vse8_v_u8m8(blk + i, __riscv_vmv_v_x_u8m8(1, vl), vl);
      __riscv_vse8_v_u8m8(blk + 4 * te + i, __riscv_vmv_v_x_u8m8((uint8_t)-128, vl), vl);
    }
    for (size_t st = 1; st < steps; st++)
      for (size_t k = 0; k < 4; k++) {
        size_t row = 4 * (st - 1) + k;
        uint8_t* dst = blk + st * step + k * 2 * te;
        for (size_t j = 0, vl; j < 2 * te; j += vl) {
          vl = __riscv_vsetvl_e8m8(2 * te - j);
          __riscv_vse8_v_u8m8(dst + j, row < K ? __riscv_vle8_v_u8m8(at + row * lda + m0 + j, vl)
                                               : __riscv_vmv_v_x_u8m8(0, vl), vl);
        }
      }
  }
}

// One step: the step's two sf.mm (A from v0-v7 / v8-v15, B from the even / odd
// registers of v16-v23 by step parity), the loads of the step after next into
// the buffers just consumed, and a readout slot of PK_U row pairs every g steps
#define PK_MM(UP, DN, AU, AD, B)                                                              \
    ".insn r 0x77, 0, 0x79, " UP ", " B ", " AU "\n\t"                                       \
    ".insn r 0x77, 0, 0x79, " DN ", " B ", " AD "\n\t"
#define PK_MM0(UP, DN) PK_MM(UP, DN, "x0", "x1", "x16")   // even steps: A v0-v7, B v16, v18, ..
#define PK_MM1(UP, DN) PK_MM(UP, DN, "x8", "x9", "x17")   // odd steps:  A v8-v15, B v17, v19, ..
#define PK_LOAD(VA, VB0, VB1, VB2, VB3)                                                       \
    "add %[t0], %[pb], %[ldb]\n\t"                                                            \
    "vl8re8.v " VA ", (%[pa])\n\t"   "add %[t1], %[t0], %[ldb]\n\t"                           \
    "vle8.v " VB0 ", (%[pb])\n\t"    "add %[t2], %[t1], %[ldb]\n\t"                           \
    "vle8.v " VB1 ", (%[t0])\n\t"    "add %[pa], %[pa], %[astep]\n\t"                         \
    "vle8.v " VB2 ", (%[t1])\n\t"    "add %[pb], %[pb], %[ldb4]\n\t"                          \
    "vle8.v " VB3 ", (%[t2])\n\t"
#define PK_LD0 PK_LOAD("v0", "v16", "v18", "v20", "v22")
#define PK_LD1 PK_LOAD("v8", "v17", "v19", "v21", "v23")
#define PK_PAIR                                                                               \
    ".insn r 0x57, 6, 0x21, x24, %[tssu], x31\n\t"                /* sf.vtmv.v.t v24 */       \
    ".insn r 0x57, 6, 0x21, x28, %[tssl], x31\n\t"                /* sf.vtmv.v.t v28 */       \
    "addi %[tssu], %[tssu], 1\n\t"                                                            \
    "vse32.v v24, (%[dstu])\n\t"                                                              \
    "addi %[tssl], %[tssl], 1\n\t"                                                            \
    "vse32.v v28, (%[dstl])\n\t"                                                              \
    "add %[dstu], %[dstu], %[nst]\n\t"                                                        \
    "add %[dstl], %[dstl], %[nst]\n\t"
#define PK_PAIRS_1 PK_PAIR
#define PK_PAIRS_2 PK_PAIR PK_PAIR
#define PK_PAIRS_4 PK_PAIR PK_PAIR PK_PAIR PK_PAIR
// Each slot issues its sf.msetmtypei once, as in the measurements quoted at the
// top (-DPK_MTYPE_ONCE there): the RTL derives vlmul from the new SEW. Spike
// needs it issued twice, as vme.h's vme_vsettnt_* do: -DPK_MTYPE_TWICE.
#ifdef PK_MTYPE_TWICE
#define PK_MTYPE(T) ".insn 4, " T "\n\t" ".insn 4, " T "\n\t"
#else
#define PK_MTYPE(T) ".insn 4, " T "\n\t"
#endif
#define PK_SLOT(PAIRS)                                                                        \
    PK_MTYPE(VME_MSETMTYPEI_E32W1)                                                            \
    ".insn r 0x57, 7, 0x44, x0, %[te], x0\n\t"                    /* sf.msettn te */          \
    PAIRS                                                                                     \
    PK_MTYPE(VME_MSETMTYPEI_E8W4A)                                                            \
    ".insn r 0x57, 7, 0x44, x0, %[te], x0\n\t"                    /* sf.msettn te */          \
    ".insn r 0x57, 7, 0x44, x0, %[te], x1\n\t"                    /* sf.msettm te */          \
    ".insn r 0x57, 7, 0x44, x0, %[four], x2\n\t"                  /* sf.msettk 4 */
// A slot every g steps: cd counts down to it (in the asm), then U pairs if
// d's block still has rows
#define PK_SLOT_EVERY_G_(U)                                                                   \
    "addi %[cd], %[cd], -1\n\t"                                                               \
    "bnez %[cd], 3f\n\t"                                                                      \
    "mv %[cd], %[g]\n\t"                                                                      \
    "beqz %[left], 3f\n\t"                                                                    \
    "addi %[left], %[left], -" #U "\n\t"                                                     \
    PK_SLOT(PK_PAIRS_##U)                                                                     \
    "3:\n\t"
#define PK_SLOT_EVERY_G(U) PK_SLOT_EVERY_G_(U)
#define PK_SLOT_G PK_SLOT_EVERY_G(PK_U)
#define PK_DO(BODY)                                                                           \
  asm volatile(BODY                                                                           \
    : [pa] "+r"(pa), [pb] "+r"(pb), [dstu] "+r"(d->dstu), [dstl] "+r"(d->dstl),               \
      [tssu] "+r"(d->tssu), [tssl] "+r"(d->tssl), [cd] "+r"(cd), [left] "+r"(d->left),        \
      [t0] "=&r"(t0), [t1] "=&r"(t1), [t2] "=&r"(t2)                                          \
    : [ldb] "r"(ldb), [ldb4] "r"(ldb4), [astep] "r"(astep), [te] "r"(te), [nst] "r"(nst),     \
      [four] "r"(four), [g] "r"(g)                                                            \
    : "memory")

// The 2te x te block at columns n0 of the m-block whose packed A^T starts at
// pa, into tile pair `pair`, reading out PK_U row pairs of d's block every g
// steps. `pair` must be a constant.
static inline __attribute__((always_inline)) void
block_pk(int pair, const uint8_t* pa, const uint8_t* b, const int8_t* bd, size_t n0, size_t N,
         size_t K, size_t te, size_t g, int* cfg, drain2_t* d) {
  const uint8_t* pb = b + n0 + 4 * N;                       // step 2's B rows: k = 4..7
  size_t ldb = N, ldb4 = 4 * N, astep = 8 * te, nst = N * sizeof(uint32_t), four = 4;
  size_t t0, t1, t2;
  size_t steps = pk_steps(K);
  size_t cd = g;                                            // steps to the next slot
  cfg_mm(cfg, te, 4);
  if (pair) { VME_VTZERO(2); VME_VTZERO(3); } else { VME_VTZERO(0); VME_VTZERO(1); }
  // steps 0 (the bias step) and 1 (k = 0..3)
  asm volatile("vl8re8.v v0, (%0)" : : "r"(pa) : "memory");
  VME_LOAD_ROW("v16", bd + n0);         VME_LOAD_ROW("v18", bd + N + n0);
  VME_LOAD_ROW("v20", bd + 2 * N + n0); VME_LOAD_ROW("v22", bd + 3 * N + n0);
  asm volatile("vl8re8.v v8, (%0)" : : "r"(pa + astep) : "memory");
  VME_LOAD_ROW("v17", b + n0);         VME_LOAD_ROW("v19", b + N + n0);
  VME_LOAD_ROW("v21", b + 2 * N + n0); VME_LOAD_ROW("v23", b + 3 * N + n0);
  pa += 2 * astep;
  size_t j = 0;
  // pairs of steps (even, odd) that both load the step after next
  for (; j + 3 < steps; j += 2) {
    if (pair) {
      PK_DO(PK_MM0("x17", "x25") PK_LD0 PK_SLOT_G);
      PK_DO(PK_MM1("x17", "x25") PK_LD1 PK_SLOT_G);
    } else {
      PK_DO(PK_MM0("x1", "x9") PK_LD0 PK_SLOT_G);
      PK_DO(PK_MM1("x1", "x9") PK_LD1 PK_SLOT_G);
    }
  }
  // the last 2-3 steps: loads only while there's a step after next; a partial
  // last k-step (K % 4 rows) takes its tk
  for (; j < steps; j++) {
    int pre = j + 2 < steps;
    if (j == steps - 1 && (K & 3)) vme_vsettk(K & 3);
    if (j & 1) {
      if (pre) { if (pair) PK_DO(PK_MM1("x17", "x25") PK_LD1 PK_SLOT_G);
                 else      PK_DO(PK_MM1("x1", "x9") PK_LD1 PK_SLOT_G); }
      else     { if (pair) PK_DO(PK_MM1("x17", "x25") PK_SLOT_G);
                 else      PK_DO(PK_MM1("x1", "x9") PK_SLOT_G); }
    } else {
      if (pre) { if (pair) PK_DO(PK_MM0("x17", "x25") PK_LD0 PK_SLOT_G);
                 else      PK_DO(PK_MM0("x1", "x9") PK_LD0 PK_SLOT_G); }
      else     { if (pair) PK_DO(PK_MM0("x17", "x25") PK_SLOT_G);
                 else      PK_DO(PK_MM0("x1", "x9") PK_SLOT_G); }
    }
  }
  // a slot leaves tk = 4; without one, a partial last step leaves its tk
  *cfg = (K & 3) ? CFG_NONE : 4;
}

// C (M x N, leading dimension N) = bias + A^T' B, with A^T packed by pack_a
// (apk), B k-major (b[k*N + n], rows 0..K-1 padded with zero rows to a
// multiple of 4) and the bias as its digit rows (bd). Software-pipelined: block
// j accumulates in one tile pair while block j-1 is read out of the other.
// noinline: its asm uses every vector register without declaring them.
static NOINLINE void vme_gemm_pk(uint32_t* c, const uint8_t* apk, const uint8_t* b, const int8_t* bd,
                                 size_t M, size_t N, size_t K, size_t te) {
  size_t astride = pk_steps(K) * 8 * te;                    // packed A^T bytes per m-block
  size_t slots = te / PK_U;                                 // to cover a block's rows
  size_t g = pk_steps(K) / slots ? pk_steps(K) / slots : 1;
  int cfg = CFG_NONE;
  drain2_t d = { c, c, 0, 0, 0 };                           // nothing to read out yet
  size_t blk = 0;
  for (size_t m0 = 0; m0 < M; m0 += 2 * te) {
    const uint8_t* pa = apk + (m0 / (2 * te)) * astride;
    for (size_t n0 = 0; n0 < N; n0 += te, blk++) {
      if (blk & 1) block_pk(1, pa, b, bd, n0, N, K, te, g, &cfg, &d);
      else         block_pk(0, pa, b, bd, n0, N, K, te, g, &cfg, &d);
      if (d.left) {                                         // what the slots didn't get to
        cfg_mv(&cfg, te);
        drain2_rest(&d, N);
      }
      drain2_start(&d, c + m0 * N + n0, 2 * (blk & 1), te, N);
    }
  }
  cfg_mv(&cfg, te);
  drain2_rest(&d, N);
  VME_VTDISCARD();
}

#define STR_(x) #x
#define STR(x) STR_(x)
#define KERNEL_NAME "vme_gemm_2x1_kbias_pk_u" STR(PK_U)

// ---------------------------------------------------------------------------
// Inputs (in DRAM, written by hart 0) and each hart's working set

static uint8_t at[K_DIM * MAX_M] LINE;           // A^T, k-major: at[k*M + m]
static uint8_t bm[K_DIM * MAX_N] LINE;           // B, k-major:   bm[k*N + n]
static int32_t c_bias[MAX_N] LINE;               // per-column bias
static uint32_t c_single[MAX_M * MAX_N] LINE;    // the one-core result, copied out of hart 0's TCM

#ifdef GEMM_IN_DRAM
static uint8_t arena[NWORKERS][TCM_SIZE] LINE;
static uint8_t* hart_mem(unsigned h) { return arena[h]; }
#define MEM_NAME "DRAM"
#else
static uint8_t* hart_mem(unsigned h) { return (uint8_t*)(TCM_BASE + h * TCM_SIZE); }
#define MEM_NAME "its own TCM"
#endif

// What one hart's kernel call touches: C's rows [r0, r0 + rows)
typedef struct {
  uint32_t* c;       // those rows of C, rows x N
  uint8_t* apk;      // those rows of A^T, packed
  uint8_t* b;        // B, rows 0..K-1 and zero rows to a multiple of 4
  int8_t* bd;        // the bias step's digit rows, 4 x N
  size_t r0, rows;
} work_t;

static size_t align64(size_t x) { return (x + 63) & ~(size_t)63; }

// Lays w out from base; returns the bytes it takes. The first `overlap` bytes
// of the packed A^T share space with the last bytes of C (see main).
static size_t layout(work_t* w, uint8_t* base, size_t r0, size_t rows, size_t N, size_t K, size_t te,
                     size_t overlap) {
  size_t off = 0;
  w->r0 = r0;
  w->rows = rows;
  w->c = (uint32_t*)(base + off);  off += align64(rows * N * sizeof(uint32_t)) - overlap;
  w->apk = base + off;             off += align64(rows / (2 * te) * pk_steps(K) * 8 * te);
  w->b = base + off;               off += align64(4 * (pk_steps(K) - 1) * N);
  w->bd = (int8_t*)(base + off);   off += align64(4 * N);
  return off;
}

static void copy_u8(uint8_t* dst, const uint8_t* src, size_t n) {
  for (size_t vl; n > 0; n -= vl, src += vl, dst += vl) {
    vl = __riscv_vsetvl_e8m8(n);
    __riscv_vse8_v_u8m8(dst, __riscv_vle8_v_u8m8(src, vl), vl);
  }
}

static void fill_u8(uint8_t* p, uint8_t x, size_t n) {
  for (size_t vl; n > 0; n -= vl, p += vl) {
    vl = __riscv_vsetvl_e8m8(n);
    __riscv_vse8_v_u8m8(p, __riscv_vmv_v_x_u8m8(x, vl), vl);
  }
}

static void fill_u32(uint32_t* p, uint32_t x, size_t n) {
  for (size_t vl; n > 0; n -= vl, p += vl) {
    vl = __riscv_vsetvl_e32m8(n);
    __riscv_vse32_v_u32m8(p, __riscv_vmv_v_x_u32m8(x, vl), vl);
  }
}

// Fills w's operands from the inputs in DRAM
static void prepare(const work_t* w, size_t M, size_t N, size_t K, size_t te) {
  pack_a(w->apk, at + w->r0, M, w->rows, K, te);
  copy_u8(w->b, bm, K * N);
  fill_u8(w->b + K * N, 0, (4 * (pk_steps(K) - 1) - K) * N);
  bias_digits(w->bd, c_bias, N);
}

static void gemm(const work_t* w, size_t N, size_t K, size_t te) {
  vme_gemm_pk(w->c, w->apk, w->b, w->bd, w->rows, N, K, te);
}

// ---------------------------------------------------------------------------
// Checking

typedef struct {
  uint64_t count;    // mismatching elements
  uint64_t row, col; // the first one
  uint32_t got, want;
} mism_t;

typedef struct {
  uint64_t marchid;
  uint64_t te;
  uint64_t fail;          // nonzero: this hart gave up (FAIL_*)
  uint64_t cycles;        // its timed kernel call in the two-core run
  uint64_t bcopy_bad;     // bytes of its B copy that differ from B
  mism_t dual;            // its rows of the two-core result
  mism_t single;          // the same rows of the one-core result
} LINE hart_result_t;
static hart_result_t result[NWORKERS];

#define FAIL_TIMEOUT 1
#define FAIL_TE 2

static inline __attribute__((always_inline)) void
note(mism_t* s, vint32m8_t want, const uint32_t* got, size_t m, size_t n, size_t vl) {
  vbool4_t ne = __riscv_vmsne_vv_i32m8_b4(__riscv_vle32_v_i32m8((const int32_t*)got, vl), want, vl);
  unsigned long cnt = __riscv_vcpop_m_b4(ne, vl);
  if (cnt == 0) return;
  if (s->count == 0) {
    long f = __riscv_vfirst_m_b4(ne, vl);
    s->row = m;
    s->col = n + f;
    s->got = got[f];
    s->want = (uint32_t)__riscv_vmv_x_s_i32m8_i32(__riscv_vslidedown_vx_i32m8(want, f, vl));
  }
  s->count += cnt;
}

// Checks C's rows [w->r0, w->r0 + w->rows) -- this hart's own result (w->c)
// and the same rows of the one-core result (c_single) -- against a plain RVV
// reference. A strip of row m of bias + A^T' B is accumulated in registers over
// k, from A^T in DRAM and the hart's copy of B (itself checked against B first).
static void check_rows(const work_t* w, size_t M, size_t N, size_t K, hart_result_t* r) {
  r->bcopy_bad = 0;
  for (size_t i = 0, n = K * N, vl; i < n; i += vl) {
    vl = __riscv_vsetvl_e8m8(n - i);
    vbool1_t ne = __riscv_vmsne_vv_u8m8_b1(__riscv_vle8_v_u8m8(w->b + i, vl), __riscv_vle8_v_u8m8(bm + i, vl), vl);
    r->bcopy_bad += __riscv_vcpop_m_b1(ne, vl);
  }
  for (size_t i = 0; i < w->rows; i++) {
    size_t m = w->r0 + i;
    for (size_t j = 0, vl; j < N; j += vl) {
      vl = __riscv_vsetvl_e32m8(N - j);
      vint32m8_t acc = __riscv_vle32_v_i32m8(c_bias + j, vl);
      for (size_t k = 0; k < K; k++) {
        vint32m8_t bk = __riscv_vsext_vf4_i32m8(__riscv_vle8_v_i8m2((const int8_t*)w->b + k * N + j, vl), vl);
        acc = __riscv_vmacc_vx_i32m8(acc, (int8_t)at[k * M + m], bk, vl);
      }
      note(&r->dual, acc, w->c + i * N + j, m, j, vl);
      note(&r->single, acc, c_single + m * N + j, m, j, vl);
    }
  }
}

// ---------------------------------------------------------------------------
// Hart 0 releases numbered steps through `go`; hart 1 reports the steps it has
// reached through `ack`. `go` holds GO_TAG | step, so that hart 1, which may
// read it before hart 0 has cleared BSS, can't mistake garbage for a step.

#define GO_TAG 0x5a5a000000000000ull
#define STEP_START   1   // hart 0 has run alone; hart 1 may prepare
#define STEP_RUN     2   // both prepared and warmed up: run the timed call
#define STEP_DONE    3   // hart 1's timed call is done
#define STEP_CHECKED 4   // hart 1 has checked its rows

static volatile uint64_t go LINE;
static volatile uint64_t ack LINE;
static volatile uint64_t shared_te LINE;

static inline uint64_t cycles(void) { return read_csr(mcycle); }
static inline void fence(void) { asm volatile("fence" ::: "memory"); }

// Waits until *p == v (exact) or *p >= v; returns 0 after TIMEOUT_CYCLES.
static int wait_for(volatile uint64_t* p, uint64_t v, int exact) {
  uint64_t t0 = cycles();
  while (exact ? *p != v : *p < v)
    if (cycles() - t0 > TIMEOUT_CYCLES) return 0;
  fence();
  return 1;
}

static void post(uint64_t step) { fence(); ack = step; }                              // hart 1
static int worker_sync(uint64_t step) { post(step); return wait_for(&go, GO_TAG | step, 1); }
static int wait_worker(uint64_t step) { return wait_for(&ack, step, 0); }            // hart 0
static void release(uint64_t step) { fence(); go = GO_TAG | step; }

// The kernel was measured under saturn-vectors' benchmark crt.S, which also
// sets mstatus bits 29-30 (MSTATUS_MS in its encoding.h); libgloss-htif's
// _start sets FS, VS and XS only. Set them the same way.
static void enable_units(void) { set_csr(mstatus, 0x60000000ul); }

static uint64_t xorshift64s(uint64_t* s) {
  *s ^= *s >> 12; *s ^= *s << 25; *s ^= *s >> 27;
  return *s * 0x2545f4914f6cdd1dull;
}

static void sizes(size_t te, size_t* M, size_t* N) {
  *M = M_BLOCKS * 2 * te;
  *N = N_BLOCKS * 2 * te;
}

// Hart 1: prepare and warm up its half, the timed call, then check its rows
static void worker(void) {
  hart_result_t* r = &result[1];
  work_t w;
  enable_units();
  if (!wait_for(&go, GO_TAG | STEP_START, 1)) return;   // hart 0 is gone: nothing to report to
  r->marchid = read_csr(marchid);
  size_t te = vme_vsettnt_e32w1((size_t)-1);
  r->te = te;
  if (te != shared_te) { r->fail = FAIL_TE; post(STEP_CHECKED); return; }
  size_t M, N, K = K_DIM;
  sizes(te, &M, &N);
  layout(&w, hart_mem(1), M / 2, M / 2, N, K, te, 0);   // fits: hart 0 checked the same size
  prepare(&w, M, N, K, te);
  gemm(&w, N, K, te);
  fill_u32(w.c, 0xdeadbeef, w.rows * N);
  fence();
  if (!worker_sync(STEP_RUN)) { r->fail = FAIL_TIMEOUT; post(STEP_CHECKED); return; }
  uint64_t t0 = cycles();
  gemm(&w, N, K, te);
  fence();
  r->cycles = cycles() - t0;
  post(STEP_DONE);
  check_rows(&w, M, N, K, r);
  post(STEP_CHECKED);
}

void __main(void) {
  if (read_csr(mhartid) == 1) worker();
  for (;;) asm volatile("wfi");
}

static int fails = 0;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void print_x100(const char* what, uint64_t num, uint64_t den) {
  uint64_t x = den ? num * 100 / den : 0;
  printf("%s%lu.%02lu", what, x / 100, x % 100);
}

int main(void) {
  enable_units();
  size_t te = vme_vsettnt_e32w1((size_t)-1);
  size_t M, N, K = K_DIM;
  sizes(te, &M, &N);
  printf("multihart-vme-gemm: %s on harts 0 and 1, TE=%lu M=%lu N=%lu K=%lu, "
         "each hart's operands and C in %s\n", KERNEL_NAME, te, M, N, K, MEM_NAME);
  if (te > MAX_TE || te != read_csr(vlenb)) {
    printf("multihart-vme-gemm: TE %lu needs MAX_TE >= TE and TE = VLEN/8 (%lu)\n", te, read_csr(vlenb));
    return 1;
  }

  // Inputs: int8 A^T and B, and a bias that fits the bias step's 16 bits
  uint64_t rng = 0x9e3779b97f4a7c15ull;
  for (size_t i = 0; i < K * (M + N); i += 8) {             // K*M and K*N are multiples of 8
    uint64_t v = xorshift64s(&rng);
    uint8_t* p = i < K * M ? &at[i] : &bm[i - K * M];
    for (int b = 0; b < 8; b++) p[b] = (uint8_t)(v >> (8 * b));
  }
  for (size_t j = 0; j < N; j++) c_bias[j] = (int32_t)(xorshift64s(&rng) & 0xffff) - 0x8000;
  for (int h = 0; h < NWORKERS; h++) result[h] = (hart_result_t){ 0 };
  ack = 0;
  shared_te = te;
  fence();

  // One core: hart 0 computes all M rows. When that working set is bigger than
  // the TCM (by 1 KB at K = 256), the end of C overlaps the start of the packed
  // A^T. C's last rows belong to the last m-block, and the kernel stores them
  // only after it has finished reading the first m-block's A^T: m-blocks run in
  // order, and each block is read out while the next one accumulates. The
  // warm-up call and the fill overwrite the shared bytes, so A^T is packed
  // again before the timed call.
  work_t w;
  size_t used = layout(&w, hart_mem(0), 0, M, N, K, te, 0);
  size_t overlap = used > TCM_SIZE ? used - TCM_SIZE : 0;          // a multiple of 64
  size_t astride = pk_steps(K) * 8 * te;                           // first m-block's packed A^T
  size_t c_late = M > 2 * te ? (M - 2 * te) * N * sizeof(uint32_t) : 0;   // C past the first m-block
  if (overlap > astride || overlap > c_late) {
    printf("multihart-vme-gemm: the one-core run needs %lu bytes, more than the %lu-byte TCM\n",
           used, TCM_SIZE);
    return 1;
  }
  if (overlap)
    printf("one core: %lu bytes over the TCM, so the last %lu bytes of C share space with the packed A^T\n",
           used - TCM_SIZE, overlap);
  layout(&w, hart_mem(0), 0, M, N, K, te, overlap);
  prepare(&w, M, N, K, te);
  gemm(&w, N, K, te);
  fill_u32(w.c, 0xdeadbeef, M * N);
  if (overlap) pack_a(w.apk, at, M, M, K, te);
  fence();
  uint64_t t0 = cycles();
  gemm(&w, N, K, te);
  fence();
  uint64_t single_cycles = cycles() - t0;
  copy_u8((uint8_t*)c_single, (const uint8_t*)w.c, M * N * sizeof(uint32_t));

  // Two cores: hart 0 rows [0, M/2), hart 1 rows [M/2, M)
  result[0].marchid = read_csr(marchid);
  result[0].te = te;
  release(STEP_START);
  layout(&w, hart_mem(0), 0, M / 2, N, K, te, 0);
  prepare(&w, M, N, K, te);
  gemm(&w, N, K, te);
  fill_u32(w.c, 0xdeadbeef, w.rows * N);
  fence();
  uint64_t wall = 0;
  int ok = wait_worker(STEP_RUN);
  if (ok) {
    uint64_t t_go = cycles();
    release(STEP_RUN);
    uint64_t t1 = cycles();
    gemm(&w, N, K, te);
    fence();
    result[0].cycles = cycles() - t1;
    ok = wait_worker(STEP_DONE);
    wall = cycles() - t_go;
  }
  check_rows(&w, M, N, K, &result[0]);
  if (ok) ok = wait_worker(STEP_CHECKED);
  CHECK(ok, "hart 1 did not reach step %lu", ack + 1);

  uint64_t macs = (uint64_t)M * N * K;
  printf("one core  (hart 0, rows 0..%lu): %lu cycles, %lu MACs/cycle\n",
         M - 1, single_cycles, macs / single_cycles);
  for (int h = 0; h < NWORKERS; h++)
    printf("two cores (hart %d, rows %lu..%lu): %lu cycles\n",
           h, h * M / 2, (h + 1) * M / 2 - 1, result[h].cycles);
  printf("two cores, wall (hart 0 releasing hart 1 to seeing it finish): %lu cycles, %lu MACs/cycle\n",
         wall, wall ? macs / wall : 0);
  print_x100("speedup ", single_cycles, wall);
  printf("x\n");

  for (int h = 0; h < NWORKERS; h++) {
    hart_result_t* r = &result[h];
    CHECK(r->fail == 0, "hart %d gave up (%lu)", h, r->fail);
    CHECK(r->marchid == MARCHID_SHUTTLE, "hart %d marchid %lu, want %d", h, r->marchid, MARCHID_SHUTTLE);
    CHECK(r->te == te, "hart %d TE %lu, hart 0's %lu", h, r->te, te);
    CHECK(r->bcopy_bad == 0, "hart %d: %lu bytes of its copy of B differ from B", h, r->bcopy_bad);
    CHECK(r->dual.count == 0, "two-core result: %lu mismatches in hart %d's rows, first C[%lu][%lu] = 0x%08x, want 0x%08x",
          r->dual.count, h, r->dual.row, r->dual.col, r->dual.got, r->dual.want);
    CHECK(r->single.count == 0, "one-core result: %lu mismatches in rows %lu..%lu, first C[%lu][%lu] = 0x%08x, want 0x%08x",
          r->single.count, h * M / 2, (h + 1) * M / 2 - 1, r->single.row, r->single.col, r->single.got, r->single.want);
  }

  if (fails) {
    printf("multihart-vme-gemm: %d checks FAILED\n", fails);
    return 1;
  }
  printf("multihart-vme-gemm: all checks passed\n");
  return 0;
}
