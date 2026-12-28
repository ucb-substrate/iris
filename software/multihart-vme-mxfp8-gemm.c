// An OCP MXFP8 block-scaled GEMM on both Iris Shuttle tiles at once (see
// multihart-vme.h for the split, the harness and the TCM size limits):
//
//   C[m][n] = sum_k (A[k][m] 2^(sa[k/32][m]-127)) (B[k][n] 2^(sb[k/32][n]-127))
//
// A^T and B are k-major e4m3, sa / sb the e8m0 scales of each 32-k block's rows
// (columns), C FP32 with one RNE rounding per k, in k order, as the OPU does.
// The kernel is saturn-vectors' vme-mxfp8-gemm mxfp8pk (the pk schedule without
// the bias step), with its globals as arguments. Before a 32-k block's first
// step, its row and column scales are loaded into v24-v26 and given to the
// accumulating tile pair with vtscale. Needs the MxScale OPU (IrisConfig
// opuMxScale, the default).
//
// -DNO_SCALE: the same FP8 GEMM without the block scales (every scale 127, so
// 2^0, and no vtscale), for Spike, which has no vtscale.
//
// -DNO_REF_ARRAYS: no FP32 reference arrays; check() rebuilds each hart's rows
// of the reference as it goes, bit for bit the same. 1.9 MB of static data at
// 128x192x1120 drops to 571 KB, and RTL runs skip most of make_inputs (8M
// cycles at 128x128x1024). Passes at 128x128x{1024,1376} and 128x192x1120.

#define PROG "multihart-vme-mxfp8-gemm"
#define PK_MM_F3 "1"                                                    // sf.mm.e4.e4
#define VME_MSETMTYPEI_MM "0x88407057 | (3 << 15)"                      // e8w4, altfmt 0: B e4m3
#ifdef NO_SCALE
#define KERNEL_NAME "fp8pk (vme_gemm_2x1 pk_u" STR(PK_U) " schedule, no block scales)"
#else
#define KERNEL_NAME "mxfp8pk (vme_gemm_2x1 pk_u" STR(PK_U) " schedule, vtscale)"
#endif
#include "multihart-vme.h"

#define BLK 32                // k per MX scale block
#if K_DIM % BLK
#error "K_DIM must be a multiple of 32"
#endif

// ---------------------------------------------------------------------------
// The kernel

static inline void cfg_mm(size_t te) {
  vme_vsettnt_e8w4(te);
  vme_vsettm(te);
  vme_vsettk(4);
}

// Packed A^T: per m-block of 2te rows (at pk + m0 * K), K/4 steps of 8te bytes,
// each k-step's 4 rows of both tiles for one vl8re8.v (te must be VLEN/8)
static void pack_a(uint8_t* pk, const uint8_t* at, size_t lda, size_t rows, size_t K, size_t te) {
  for (size_t m0 = 0; m0 < rows; m0 += 2 * te)
    for (size_t k = 0; k < K; k++) {
      uint8_t* dst = pk + m0 * K + (k / 4) * 8 * te + (k % 4) * 2 * te;
      for (size_t j = 0, vl; j < 2 * te; j += vl) {
        vl = __riscv_vsetvl_e8m8(2 * te - j);
        __riscv_vse8_v_u8m8(dst + j, __riscv_vle8_v_u8m8(at + k * lda + m0 + j, vl), vl);
      }
    }
}

// A 32-k block's scales for tile pair `pair`: rows of the upper (sa_p) and lower
// (sa_p + te) tiles, and the columns (sb_p) of both
static ALWAYS_INLINE void pk_scales(int pair, const uint8_t* sa_p, const uint8_t* sb_p, size_t te) {
  VME_LOAD_ROW("v24", sa_p); VME_LOAD_ROW("v25", sa_p + te); VME_LOAD_ROW("v26", sb_p);
  VME_VTSCALE(vme_tss(2 * pair, VME_TSS_ROW, 0), 24);
  VME_VTSCALE(vme_tss(2 * pair + 1, VME_TSS_ROW, 0), 25);
  VME_VTSCALE(vme_tss(2 * pair, VME_TSS_COL, 0), 26);
  VME_VTSCALE(vme_tss(2 * pair + 1, VME_TSS_COL, 0), 26);
}

// The 2te x te block at rows m0, columns n0 into tile pair `pair` (a constant),
// reading out d's block as it goes. Under e8w4, tk = 4.
static ALWAYS_INLINE void
block_pk(int pair, const uint8_t* apk, const uint8_t* b, const uint8_t* sa, const uint8_t* sb,
         size_t m0, size_t n0, size_t M, size_t N, size_t K, size_t te, size_t g, drain2_t* d) {
  const uint8_t* pa = apk + m0 * K;
  const uint8_t* pb = b + n0;
  size_t ldb = N, ldb4 = 4 * N, astep = 8 * te, nst = N * sizeof(uint32_t), four = 4;
  size_t t0, t1, t2;
  size_t steps = K / 4, cd = g;
  if (pair) { VME_VTZERO(2); VME_VTZERO(3); } else { VME_VTZERO(0); VME_VTZERO(1); }
  asm volatile("vl8re8.v v0, (%0)" : : "r"(pa) : "memory");                // steps 0 and 1
  VME_LOAD_ROW("v16", pb);         VME_LOAD_ROW("v18", pb + N);
  VME_LOAD_ROW("v20", pb + 2 * N); VME_LOAD_ROW("v22", pb + 3 * N);
  asm volatile("vl8re8.v v8, (%0)" : : "r"(pa + astep) : "memory");
  VME_LOAD_ROW("v17", pb + 4 * N); VME_LOAD_ROW("v19", pb + 5 * N);
  VME_LOAD_ROW("v21", pb + 6 * N); VME_LOAD_ROW("v23", pb + 7 * N);
  pa += 2 * astep;
  pb += 8 * N;
  for (size_t j = 0; j < steps; j += 2) {
#ifndef NO_SCALE
    if (!(j & 7)) pk_scales(pair, sa + (j / 8) * M + m0, sb + (j / 8) * N + n0, te);
#endif
    if (j + 2 < steps) {
      if (pair) { PK_DO(PK_MM0("x16", "x24") PK_LD0 PK_SLOT_G); PK_DO(PK_MM1("x16", "x24") PK_LD1 PK_SLOT_G); }
      else      { PK_DO(PK_MM0("x0", "x8")   PK_LD0 PK_SLOT_G); PK_DO(PK_MM1("x0", "x8")   PK_LD1 PK_SLOT_G); }
    } else {
      if (pair) { PK_DO(PK_MM0("x16", "x24") PK_SLOT_G); PK_DO(PK_MM1("x16", "x24") PK_SLOT_G); }
      else      { PK_DO(PK_MM0("x0", "x8")   PK_SLOT_G); PK_DO(PK_MM1("x0", "x8")   PK_SLOT_G); }
    }
  }
}

// C (M x N FP32) = the MXFP8 product: A^T packed by pack_a, B k-major, scales
// sa[(k/32)*M + m] and sb[(k/32)*N + n]. Block j accumulates in one tile pair
// while block j-1 is read out of the other. noinline: the asm uses every vector
// register undeclared.
static NOINLINE void vme_mxgemm_pk(uint32_t* c, const uint8_t* apk, const uint8_t* b,
                                   const uint8_t* sa, const uint8_t* sb,
                                   size_t M, size_t N, size_t K, size_t te) {
  size_t slots = te / PK_U;
  size_t g = (K / 4) / slots ? (K / 4) / slots : 1;
  drain2_t d = { c, c, 0, 0, 0 };
  size_t blk = 0;
  cfg_mm(te);
  for (size_t m0 = 0; m0 < M; m0 += 2 * te) {
    for (size_t n0 = 0; n0 < N; n0 += te, blk++) {
      if (blk & 1) block_pk(1, apk, b, sa, sb, m0, n0, M, N, K, te, g, &d);
      else         block_pk(0, apk, b, sa, sb, m0, n0, M, N, K, te, g, &d);
      PROF_TICK();
      if (d.left) { vme_vsettnt_e32w1(te); drain2_rest(&d, N); cfg_mm(te); }
      drain2_start(&d, c + m0 * N + n0, 2 * (blk & 1), te, N);
    }
  }
  vme_vsettnt_e32w1(te);
  drain2_rest(&d, N);
  VME_VTDISCARD();
}

// ---------------------------------------------------------------------------
// Inputs, each hart's share, and the reference

static uint8_t at[K_DIM * MAX_M] LINE;              // A^T, e4m3: at[k*M + m]
static uint8_t bm[K_DIM * MAX_N] LINE;              // B, e4m3:   bm[k*N + n]
static uint8_t sa_in[(K_DIM / BLK) * MAX_M] LINE;   // e8m0:      sa_in[(k/32)*M + m]
static uint8_t sb_in[(K_DIM / BLK) * MAX_N] LINE;   //            sb_in[(k/32)*N + n]
#ifdef NO_REF_ARRAYS
// -DNO_REF_ARRAYS: no FP32 copies of the scaled operands (1.4 MB at
// 128x192x1120); check() scales them as it goes, into each hart's rows of C
// and one row of B
static float acc_rows[NWORKERS][(MAX_M / NWORKERS) * MAX_N] LINE;
static float b_row[NWORKERS][MAX_N] LINE;
#else
static float a_ref[K_DIM * MAX_M] LINE;             // the scaled operands, FP32
static float b_ref[K_DIM * MAX_N] LINE;
#endif

static struct {
  uint32_t* c;       // rows [r0, r0 + rows) of C
  uint8_t* apk;      // those rows of A^T, packed
  uint8_t* b;        // B
  uint8_t* sa;       // those rows' scales, (K/32) x rows
  uint8_t* sb;       // the column scales, (K/32) x N
  size_t r0, rows;
} work[NWORKERS];

// x (e4m3) * 2^(s-127) as FP32 bits, exact. The inputs keep e4m3's top exponent
// bit clear (no NaN codes) and s in 119..135, so every value is a normal FP32 or
// zero, and the product of two is exact in FP32 (4 significant bits each).
static float e4m3_scaled(uint8_t x, uint8_t s) {
  uint32_t sign = (uint32_t)(x >> 7) << 31, e = (x >> 3) & 15, m = x & 7, bits;
  if (e) {
    bits = sign | ((e + s - 7) << 23) | (m << 20);
  } else if (m) {                                           // subnormal: m * 2^-9
    uint32_t p = m >= 4 ? 2 : m >= 2 ? 1 : 0;
    bits = sign | ((p + s - 9) << 23) | ((m << (23 - p)) & 0x7fffff);
  } else {
    bits = sign;
  }
  union { uint32_t u; float f; } v = { bits };
  return v.f;
}

static void make_inputs(size_t M, size_t N, size_t K) {
  uint64_t rng = 0x9e3779b97f4a7c15ull;
  for (size_t i = 0; i < K * (M + N); i += 8) {             // K*M and K*N are multiples of 8
    uint64_t v = xorshift64s(&rng);
    uint8_t* p = i < K * M ? &at[i] : &bm[i - K * M];
    for (int b = 0; b < 8; b++) p[b] = (uint8_t)(v >> (8 * b)) & 0xbf;
  }
#ifdef NO_SCALE
  for (size_t i = 0; i < (K / BLK) * M; i++) sa_in[i] = 127;
  for (size_t i = 0; i < (K / BLK) * N; i++) sb_in[i] = 127;
#else
  for (size_t i = 0; i < (K / BLK) * M; i++) sa_in[i] = 119 + xorshift64s(&rng) % 17;
  for (size_t i = 0; i < (K / BLK) * N; i++) sb_in[i] = 119 + xorshift64s(&rng) % 17;
#endif
#ifndef NO_REF_ARRAYS
  for (size_t k = 0; k < K; k++) {
    PROF_TICK();
    for (size_t m = 0; m < M; m++) a_ref[k * M + m] = e4m3_scaled(at[k * M + m], sa_in[(k / BLK) * M + m]);
    for (size_t n = 0; n < N; n++) b_ref[k * N + n] = e4m3_scaled(bm[k * N + n], sb_in[(k / BLK) * N + n]);
  }
#endif
}

static size_t setup(unsigned h, size_t r0, size_t rows, size_t M, size_t N, size_t K, size_t te, int fill) {
  uint8_t* base = hart_mem(h);
  size_t off = 0;
  work[h].r0 = r0;
  work[h].rows = rows;
  work[h].c = (uint32_t*)(base + off);  off += align64(rows * N * sizeof(uint32_t));
  work[h].apk = base + off;             off += align64(rows * K);
#ifdef B_IN_L2
  work[h].b = bm;
#else
  work[h].b = base + off;               off += align64(K * N);
#endif
  work[h].sa = base + off;              off += align64((K / BLK) * rows);
  work[h].sb = base + off;              off += align64((K / BLK) * N);
  if (fill) {
    pack_a(work[h].apk, at + r0, M, rows, K, te);
#ifndef B_IN_L2
    copy_u8(work[h].b, bm, K * N);
#endif
    for (size_t kb = 0; kb < K / BLK; kb++)
      copy_u8(work[h].sa + kb * rows, sa_in + kb * M + r0, rows);
    copy_u8(work[h].sb, sb_in, (K / BLK) * N);
  }
  return off;
}

static uint32_t* run(unsigned h, size_t N, size_t K, size_t te) {
  vme_mxgemm_pk(work[h].c, work[h].apk, work[h].b, work[h].sa, work[h].sb, work[h].rows, N, K, te);
  return work[h].c;
}

// Bit-exact: a strip of row m accumulated over k from +0 with vfmacc.vf (one
// RNE rounding per k) from the scaled operands; the hart's copy of B first
static void check(unsigned h, size_t M, size_t N, size_t K, hart_result_t* r) {
  r->bcopy_bad = count_ne_u8(work[h].b, bm, K * N);
#ifdef NO_REF_ARRAYS
  // The same sums in the same k order, all of the hart's rows at once: per k,
  // B's row scaled once, then each row's acc += a * that row (vfmacc.vf)
  size_t rows = work[h].rows, r0 = work[h].r0;
  float* acc = acc_rows[h];
  float* br = b_row[h];
  fill_u32((uint32_t*)acc, 0, rows * N);                    // +0.0f
  for (size_t k = 0; k < K; k++) {
    PROF_TICK();
    for (size_t n = 0; n < N; n++) br[n] = e4m3_scaled(bm[k * N + n], sb_in[(k / BLK) * N + n]);
    for (size_t i = 0; i < rows; i++) {
      float a = e4m3_scaled(at[k * M + r0 + i], sa_in[(k / BLK) * M + r0 + i]);
      for (size_t j = 0, vl; j < N; j += vl) {
        vl = __riscv_vsetvl_e32m8(N - j);
        vfloat32m8_t v = __riscv_vle32_v_f32m8(acc + i * N + j, vl);
        __riscv_vse32_v_f32m8(acc + i * N + j, __riscv_vfmacc_vf_f32m8(v, a, __riscv_vle32_v_f32m8(br + j, vl), vl), vl);
      }
    }
  }
  for (size_t i = 0; i < rows; i++) {
    size_t m = r0 + i;
    for (size_t j = 0, vl; j < N; j += vl) {
      vl = __riscv_vsetvl_e32m8(N - j);
      vuint32m8_t want = __riscv_vle32_v_u32m8((const uint32_t*)acc + i * N + j, vl);
      note(&r->dual, want, work[h].c + i * N + j, m, j, vl);
      note(&r->single, want, c_single + m * N + j, m, j, vl);
    }
  }
#else
  for (size_t i = 0; i < work[h].rows; i++) {
    size_t m = work[h].r0 + i;
    PROF_TICK();
    for (size_t j = 0, vl; j < N; j += vl) {
      vl = __riscv_vsetvl_e32m8(N - j);
      vfloat32m8_t acc = __riscv_vfmv_v_f_f32m8(0.0f, vl);
      for (size_t k = 0; k < K; k++)
        acc = __riscv_vfmacc_vf_f32m8(acc, a_ref[k * M + m], __riscv_vle32_v_f32m8(b_ref + k * N + j, vl), vl);
      vuint32m8_t want = __riscv_vreinterpret_v_f32m8_u32m8(acc);
      note(&r->dual, want, work[h].c + i * N + j, m, j, vl);
      note(&r->single, want, c_single + m * N + j, m, j, vl);
    }
  }
#endif
}
