// A fused int8 GEMM + bias on both Iris Shuttle tiles at once (see
// multihart-vme.h for the split, the harness and the TCM size limits):
//
//   C[m][n] = bias[n] + sum_k At[k][m] * B[k][n]      (signed int8 -> int32)
//
// The kernel is saturn-vectors' vme-fused-gemm-transpose-dbuf
// vme_gemm_2x1_kbias_pk_u2, with its globals as arguments so each hart can
// point them at its own TCM. It folds the bias into the matmul as an extra
// k-step. -DPK_U=1 or 4 builds the u1 or u4 variant.

#define PROG "multihart-vme-gemm"
#define PK_MM_F3 "0"                                                    // sf.mm.s.s
#define VME_MSETMTYPEI_MM "0x88407057 | (3 << 15) | (1 << 28)"          // e8w4, altfmt: B signed
#define KERNEL_NAME "vme_gemm_2x1_kbias_pk_u" STR(PK_U)
#include "multihart-vme.h"

#if defined(B_IN_L2) && K_DIM % 4
#error "B_IN_L2 needs K_DIM a multiple of 4 (the kernel reads B in 4-row steps)"
#endif

// ---------------------------------------------------------------------------
// The kernel

// Matrix type tracking, so a type is set only when it changes: CFG_MV is e32w1
// (readout), 1..4 e8w4 with that tk, CFG_NONE unknown
#define CFG_NONE (-1)
#define CFG_MV   0

static inline void cfg_mm(int* cfg, size_t te, size_t kk) {
  if (*cfg <= CFG_MV) {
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

// The bias step: A rows (1, 1, -128, -128) and B rows d0..d3 with
// bias[n] = d0 + d1 - 128 (d2 + d3), bias in [-32768, 32767]. With
// s = min(-floor(x/128), 254) and r = x + 128 s: d0 + d1 = r, d2 + d3 = s, halved.
static void bias_digits(int8_t* bd, const int32_t* bias, size_t N) {
  for (size_t n = 0, vl; n < N; n += vl) {
    vl = __riscv_vsetvl_e32m4(N - n);
    vint32m4_t x = __riscv_vle32_v_i32m4(bias + n, vl);
    vint32m4_t s = __riscv_vmin_vx_i32m4(__riscv_vneg_v_i32m4(__riscv_vsra_vx_i32m4(x, 7, vl), vl), 254, vl);
    vint32m4_t r = __riscv_vadd_vv_i32m4(x, __riscv_vsll_vx_i32m4(s, 7, vl), vl);
    vint32m4_t d0 = __riscv_vsra_vx_i32m4(r, 1, vl);
    vint32m4_t d2 = __riscv_vsra_vx_i32m4(s, 1, vl);
#define STORE_DIGITS(row, v) \
    __riscv_vse8_v_i8m1(bd + (row) * N + n, __riscv_vncvt_x_x_w_i8m1(__riscv_vncvt_x_x_w_i16m2((v), vl), vl), vl)
    STORE_DIGITS(0, d0);
    STORE_DIGITS(1, __riscv_vsub_vv_i32m4(r, d0, vl));
    STORE_DIGITS(2, d2);
    STORE_DIGITS(3, __riscv_vsub_vv_i32m4(s, d2, vl));
#undef STORE_DIGITS
  }
}

// Packed A^T: per m-block of 2te rows, K/4 + 1 steps of 8te bytes, the bias
// step first, then each k-step's 4 rows of both tiles, for one vl8re8.v (upper
// tile into the even registers, lower into the odd: te must be VLEN/8)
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

// The 2te x te block at columns n0 of the m-block whose packed A^T is at pa,
// into tile pair `pair` (a constant), reading out d's block as it goes
static ALWAYS_INLINE void
block_pk(int pair, const uint8_t* pa, const uint8_t* b, const int8_t* bd, size_t n0, size_t N,
         size_t K, size_t te, size_t g, int* cfg, drain2_t* d) {
  const uint8_t* pb = b + n0 + 4 * N;                       // step 2's B rows: k = 4..7
  size_t ldb = N, ldb4 = 4 * N, astep = 8 * te, nst = N * sizeof(uint32_t), four = 4;
  size_t t0, t1, t2;
  size_t steps = pk_steps(K);
  size_t cd = g;
  cfg_mm(cfg, te, 4);
  if (pair) { VME_VTZERO(2); VME_VTZERO(3); } else { VME_VTZERO(0); VME_VTZERO(1); }
  // steps 0 (bias) and 1 (k = 0..3)
  asm volatile("vl8re8.v v0, (%0)" : : "r"(pa) : "memory");
  VME_LOAD_ROW("v16", bd + n0);         VME_LOAD_ROW("v18", bd + N + n0);
  VME_LOAD_ROW("v20", bd + 2 * N + n0); VME_LOAD_ROW("v22", bd + 3 * N + n0);
  asm volatile("vl8re8.v v8, (%0)" : : "r"(pa + astep) : "memory");
  VME_LOAD_ROW("v17", b + n0);         VME_LOAD_ROW("v19", b + N + n0);
  VME_LOAD_ROW("v21", b + 2 * N + n0); VME_LOAD_ROW("v23", b + 3 * N + n0);
  pa += 2 * astep;
  size_t j = 0;
  for (; j + 3 < steps; j += 2) {                           // step pairs that load the step after next
    if (pair) { PK_DO(PK_MM0("x17", "x25") PK_LD0 PK_SLOT_G); PK_DO(PK_MM1("x17", "x25") PK_LD1 PK_SLOT_G); }
    else      { PK_DO(PK_MM0("x1", "x9")   PK_LD0 PK_SLOT_G); PK_DO(PK_MM1("x1", "x9")   PK_LD1 PK_SLOT_G); }
  }
  // the last 2-3 steps; a partial last k-step (K % 4 rows) takes its tk
  for (; j < steps; j++) {
    int pre = j + 2 < steps;
    if (j == steps - 1 && (K & 3)) vme_vsettk(K & 3);
    if (j & 1) {
      if (pre) { if (pair) PK_DO(PK_MM1("x17", "x25") PK_LD1 PK_SLOT_G); else PK_DO(PK_MM1("x1", "x9") PK_LD1 PK_SLOT_G); }
      else     { if (pair) PK_DO(PK_MM1("x17", "x25") PK_SLOT_G);        else PK_DO(PK_MM1("x1", "x9") PK_SLOT_G); }
    } else {
      if (pre) { if (pair) PK_DO(PK_MM0("x17", "x25") PK_LD0 PK_SLOT_G); else PK_DO(PK_MM0("x1", "x9") PK_LD0 PK_SLOT_G); }
      else     { if (pair) PK_DO(PK_MM0("x17", "x25") PK_SLOT_G);        else PK_DO(PK_MM0("x1", "x9") PK_SLOT_G); }
    }
  }
  *cfg = (K & 3) ? CFG_NONE : 4;                            // a slot leaves tk = 4
}

// C (M x N) = bias + A^T' B: A^T packed by pack_a, B k-major and zero-padded to
// a multiple of 4 rows, the bias as its digit rows. Block j accumulates in one
// tile pair while block j-1 is read out of the other. noinline: the asm uses
// every vector register undeclared.
static NOINLINE void vme_gemm_pk(uint32_t* c, const uint8_t* apk, const uint8_t* b, const int8_t* bd,
                                 size_t M, size_t N, size_t K, size_t te) {
  size_t astride = pk_steps(K) * 8 * te;
  size_t slots = te / PK_U;
  size_t g = pk_steps(K) / slots ? pk_steps(K) / slots : 1;
  int cfg = CFG_NONE;
  drain2_t d = { c, c, 0, 0, 0 };
  size_t blk = 0;
  for (size_t m0 = 0; m0 < M; m0 += 2 * te) {
    const uint8_t* pa = apk + (m0 / (2 * te)) * astride;
    for (size_t n0 = 0; n0 < N; n0 += te, blk++) {
      if (blk & 1) block_pk(1, pa, b, bd, n0, N, K, te, g, &cfg, &d);
      else         block_pk(0, pa, b, bd, n0, N, K, te, g, &cfg, &d);
      PROF_TICK();
      if (d.left) { cfg_mv(&cfg, te); drain2_rest(&d, N); }
      drain2_start(&d, c + m0 * N + n0, 2 * (blk & 1), te, N);
    }
  }
  cfg_mv(&cfg, te);
  drain2_rest(&d, N);
  VME_VTDISCARD();
}

// ---------------------------------------------------------------------------
// Inputs, each hart's share, and the reference

static uint8_t at[K_DIM * MAX_M] LINE;           // A^T: at[k*M + m]
static uint8_t bm[K_DIM * MAX_N] LINE;           // B:   bm[k*N + n]
static int32_t c_bias[MAX_N] LINE;

static struct {
  uint32_t* c;       // rows [r0, r0 + rows) of C
  uint8_t* apk;      // those rows of A^T, packed
  uint8_t* b;        // B, zero-padded to a multiple of 4 rows
  int8_t* bd;        // the bias digit rows, 4 x N
  size_t r0, rows;
} work[NWORKERS];

static void make_inputs(size_t M, size_t N, size_t K) {
  uint64_t rng = 0x9e3779b97f4a7c15ull;
  for (size_t i = 0; i < K * (M + N); i += 8) {             // K*M and K*N are multiples of 8
    uint64_t v = xorshift64s(&rng);
    uint8_t* p = i < K * M ? &at[i] : &bm[i - K * M];
    for (int b = 0; b < 8; b++) p[b] = (uint8_t)(v >> (8 * b));
  }
  for (size_t j = 0; j < N; j++) c_bias[j] = (int32_t)(xorshift64s(&rng) & 0xffff) - 0x8000;
}

static size_t setup(unsigned h, size_t r0, size_t rows, size_t M, size_t N, size_t K, size_t te, int fill) {
  uint8_t* base = hart_mem(h);
  size_t off = 0, bpad = 4 * (pk_steps(K) - 1) * N;
  (void)bpad;
  work[h].r0 = r0;
  work[h].rows = rows;
  work[h].c = (uint32_t*)(base + off);  off += align64(rows * N * sizeof(uint32_t));
  work[h].apk = base + off;             off += align64(rows / (2 * te) * pk_steps(K) * 8 * te);
#ifdef B_IN_L2
  work[h].b = bm;
#else
  work[h].b = base + off;               off += align64(bpad);
#endif
  work[h].bd = (int8_t*)(base + off);   off += align64(4 * N);
  if (fill) {
    pack_a(work[h].apk, at + r0, M, rows, K, te);
#ifndef B_IN_L2
    copy_u8(work[h].b, bm, K * N);
    for (size_t i = K * N, vl; i < bpad; i += vl) {
      vl = __riscv_vsetvl_e8m8(bpad - i);
      __riscv_vse8_v_u8m8(work[h].b + i, __riscv_vmv_v_x_u8m8(0, vl), vl);
    }
#endif
    bias_digits(work[h].bd, c_bias, N);
  }
  return off;
}

static uint32_t* run(unsigned h, size_t N, size_t K, size_t te) {
  vme_gemm_pk(work[h].c, work[h].apk, work[h].b, work[h].bd, work[h].rows, N, K, te);
  return work[h].c;
}

// A strip of row m of bias + A^T' B, accumulated in registers over k from A^T
// in DRAM and the hart's copy of B (itself checked against B first)
static void check(unsigned h, size_t M, size_t N, size_t K, hart_result_t* r) {
  r->bcopy_bad = count_ne_u8(work[h].b, bm, K * N);
  for (size_t i = 0; i < work[h].rows; i++) {
    size_t m = work[h].r0 + i;
    PROF_TICK();
    for (size_t j = 0, vl; j < N; j += vl) {
      vl = __riscv_vsetvl_e32m8(N - j);
      vint32m8_t acc = __riscv_vle32_v_i32m8(c_bias + j, vl);
      for (size_t k = 0; k < K; k++) {
        vint32m8_t bk = __riscv_vsext_vf4_i32m8(__riscv_vle8_v_i8m2((const int8_t*)work[h].b + k * N + j, vl), vl);
        acc = __riscv_vmacc_vx_i32m8(acc, (int8_t)at[k * M + m], bk, vl);
      }
      vuint32m8_t want = __riscv_vreinterpret_v_i32m8_u32m8(acc);
      note(&r->dual, want, work[h].c + i * N + j, m, j, vl);
      note(&r->single, want, c_single + m * N + j, m, j, vl);
    }
  }
}
