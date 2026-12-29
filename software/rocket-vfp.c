// Vector and scalar FP on Rocket's vector unit (hart 2) and on Shuttle's
// (hart 0), against exact expected values.
//
// Each hart runs a short list of FP operations on small integers, whose
// results are exact: vector FMA-class ops (vfmacc/vfmul/vfadd, .vf and .vv),
// ops outside the FMA (vfmv.v.f, vfmin, vfsgnjn, vfcvt, vfmv.f.s, vfredosum)
// and scalar fmadd/fmul/fadd, at SEW 16, 32 and 64. The .vf ops cover the
// scalar FP operand a core hands its vector unit. Hart 0 checks both harts'
// results and prints the mismatches. Hart 1 parks.

#include <stdint.h>
#include <stdio.h>
#include <riscv-pk/encoding.h>

#define NHARTS 3
#define ROCKET_HART 2
#define GO_MAGIC 0x5a5a1234u
#define TIMEOUT_CYCLES 20000000ull
#define VL 4
#define LINE __attribute__((aligned(64)))

enum {
  T_VFMACC_VF_S, T_VFMACC_VV_S, T_VFMUL_VF_S, T_VFMUL_VV_S, T_VFADD_VF_S,
  T_VFADD_VV_S, T_VFMV_V_F_S, T_VFMIN_VF_S, T_VFMIN_VV_S, T_VFSGNJN_VV_S,
  T_VFCVT_F_X_S, T_VFMV_F_S_S, T_VFREDOSUM_S, T_FMADD_S, T_FMUL_S, T_FADD_S,
  T_VFMACC_VF_D, T_VFMACC_VV_D, T_VFADD_VV_D, T_VFMUL_VF_D, T_FMADD_D,
  T_VFMACC_VF_H, T_VFADD_VV_H, T_VFWMACC_VF_S,
  NTESTS
};

static const char *names[NTESTS] = {
  "vfmacc.vf e32", "vfmacc.vv e32", "vfmul.vf e32", "vfmul.vv e32", "vfadd.vf e32",
  "vfadd.vv e32", "vfmv.v.f e32", "vfmin.vf e32", "vfmin.vv e32", "vfsgnjn.vv e32",
  "vfcvt.f.x.v e32", "vfmv.f.s e32", "vfredosum e32", "fmadd.s", "fmul.s", "fadd.s",
  "vfmacc.vf e64", "vfmacc.vv e64", "vfadd.vv e64", "vfmul.vf e64", "fmadd.d",
  "vfmacc.vf e16", "vfadd.vv e16", "vfwmacc.vf e32>64",
};

// Inputs: x = {1, 2, -3, 4}, y = {5, -6, 7, 8}, s = 3.
#define X0 1
#define X1 2
#define X2 (-3)
#define X3 4
#define Y0 5
#define Y1 (-6)
#define Y2 7
#define Y3 8
#define S 3

static const float fx[VL] = {X0, X1, X2, X3}, fy[VL] = {Y0, Y1, Y2, Y3};
static const double dx[VL] = {X0, X1, X2, X3}, dy[VL] = {Y0, Y1, Y2, Y3};
static const _Float16 hx[VL] = {X0, X1, X2, X3}, hy[VL] = {Y0, Y1, Y2, Y3};
static const int32_t ix[VL] = {X0, X1, X2, X3};
static volatile float fs_mem = S;
static volatile double ds_mem = S;
static volatile _Float16 hs_mem = S;

// Expected values, as doubles; converted to each test's format.
#define EXP4(a, b, c, d) {a, b, c, d}
static const double expected[NTESTS][VL] = {
  [T_VFMACC_VF_S] = EXP4(Y0 + S * X0, Y1 + S * X1, Y2 + S * X2, Y3 + S * X3),
  [T_VFMACC_VV_S] = EXP4(Y0 + X0 * X0, Y1 + X1 * X1, Y2 + X2 * X2, Y3 + X3 * X3),
  [T_VFMUL_VF_S] = EXP4(S * X0, S * X1, S * X2, S * X3),
  [T_VFMUL_VV_S] = EXP4(X0 * Y0, X1 * Y1, X2 * Y2, X3 * Y3),
  [T_VFADD_VF_S] = EXP4(X0 + S, X1 + S, X2 + S, X3 + S),
  [T_VFADD_VV_S] = EXP4(X0 + Y0, X1 + Y1, X2 + Y2, X3 + Y3),
  [T_VFMV_V_F_S] = EXP4(S, S, S, S),
  [T_VFMIN_VF_S] = EXP4(X0 < S ? X0 : S, X1 < S ? X1 : S, X2 < S ? X2 : S, X3 < S ? X3 : S),
  [T_VFMIN_VV_S] = EXP4(X0 < Y0 ? X0 : Y0, X1 < Y1 ? X1 : Y1, X2 < Y2 ? X2 : Y2, X3 < Y3 ? X3 : Y3),
  [T_VFSGNJN_VV_S] = EXP4(-X0, -X1, -X2, -X3),
  [T_VFCVT_F_X_S] = EXP4(X0, X1, X2, X3),
  [T_VFMV_F_S_S] = EXP4(X0, 0, 0, 0),
  [T_VFREDOSUM_S] = EXP4(Y0 + X0 + X1 + X2 + X3, 0, 0, 0),
  [T_FMADD_S] = EXP4(S * X1 + Y0, 0, 0, 0),
  [T_FMUL_S] = EXP4(S * X1, 0, 0, 0),
  [T_FADD_S] = EXP4(S + X1, 0, 0, 0),
  [T_VFMACC_VF_D] = EXP4(Y0 + S * X0, Y1 + S * X1, Y2 + S * X2, Y3 + S * X3),
  [T_VFMACC_VV_D] = EXP4(Y0 + X0 * X0, Y1 + X1 * X1, Y2 + X2 * X2, Y3 + X3 * X3),
  [T_VFADD_VV_D] = EXP4(X0 + Y0, X1 + Y1, X2 + Y2, X3 + Y3),
  [T_VFMUL_VF_D] = EXP4(S * X0, S * X1, S * X2, S * X3),
  [T_FMADD_D] = EXP4(S * X1 + Y0, 0, 0, 0),
  [T_VFMACC_VF_H] = EXP4(Y0 + S * X0, Y1 + S * X1, Y2 + S * X2, Y3 + S * X3),
  [T_VFADD_VV_H] = EXP4(X0 + Y0, X1 + Y1, X2 + Y2, X3 + Y3),
  [T_VFWMACC_VF_S] = EXP4(Y0 + S * X0, Y1 + S * X1, Y2 + S * X2, Y3 + S * X3),
};
// Element width of each test's result, in bytes; number of result elements.
static int ewidth(int t)
{
  switch (t) {
  case T_VFMACC_VF_D: case T_VFMACC_VV_D: case T_VFADD_VV_D: case T_VFMUL_VF_D:
  case T_FMADD_D: case T_VFWMACC_VF_S:
    return 8;
  case T_VFMACC_VF_H: case T_VFADD_VV_H:
    return 2;
  default:
    return 4;
  }
}
static int nelems(int t)
{
  switch (t) {
  case T_VFMV_F_S_S: case T_VFREDOSUM_S: case T_FMADD_S: case T_FMUL_S: case T_FADD_S:
  case T_FMADD_D:
    return 1;
  default:
    return VL;
  }
}

static volatile uint32_t go LINE;
static volatile uint64_t done[NHARTS] LINE;
static volatile uint64_t res[NHARTS][NTESTS][VL] LINE;

static inline uint64_t hartid(void) { return read_csr(mhartid); }
static inline uint64_t cycles(void) { return read_csr(mcycle); }

static uint64_t bits_f(float f) { union { float f; uint32_t u; } c = { .f = f }; return c.u; }
static uint64_t bits_d(double d) { union { double d; uint64_t u; } c = { .d = d }; return c.u; }
static uint64_t bits_h(_Float16 h) { union { _Float16 h; uint16_t u; } c = { .h = h }; return c.u; }

static void put_f(unsigned h, int t, const float *v, int n)
{
  for (int i = 0; i < n; i++) res[h][t][i] = bits_f(v[i]);
}
static void put_d(unsigned h, int t, const double *v, int n)
{
  for (int i = 0; i < n; i++) res[h][t][i] = bits_d(v[i]);
}
static void put_h(unsigned h, int t, const _Float16 *v, int n)
{
  for (int i = 0; i < n; i++) res[h][t][i] = bits_h(v[i]);
}

// Each op is its own asm block with its own vsetivli. No intrinsics: GCC 13.2
// left out the first vsetvli of an intrinsics version of this function.
#define VOP(sew, lmul, ld, st, xin, yin, op, out, sc)                         \
  asm volatile("vsetivli zero, 4, " sew ", " lmul ", ta, ma\n"                  \
               ld " v1, (%[x])\n"                                               \
               ld " v2, (%[y])\n"                                               \
               "vmv1r.v v3, v2\n"                                               \
               op "\n"                                                          \
               st " v3, (%[o])\n"                                               \
               : : [o] "r"(out), [x] "r"(xin), [y] "r"(yin), [s] "f"(sc)        \
               : "v1", "v2", "v3", "memory")
#define VOP32(op, sc) VOP("e32", "m1", "vle32.v", "vse32.v", fx, fy, op, of, sc)
#define VOP64(op, sc) VOP("e64", "m1", "vle64.v", "vse64.v", dx, dy, op, od, sc)
#define VOP16(op, sc) VOP("e16", "m1", "vle16.v", "vse16.v", hx, hy, op, oh, sc)

static void probe(unsigned h)
{
  float of[VL];
  double od[VL];
  _Float16 oh[VL];
  float s = fs_mem;
  double sd = ds_mem;
  _Float16 sh = hs_mem;
  float r;
  double rd;

  // e32. v1 = x, v2 = v3 = y; the result is v3.
  VOP32("vfmacc.vf v3, %[s], v1", s);   put_f(h, T_VFMACC_VF_S, of, VL);
  VOP32("vfmacc.vv v3, v1, v1", s);     put_f(h, T_VFMACC_VV_S, of, VL);
  VOP32("vfmul.vf v3, v1, %[s]", s);    put_f(h, T_VFMUL_VF_S, of, VL);
  VOP32("vfmul.vv v3, v1, v2", s);      put_f(h, T_VFMUL_VV_S, of, VL);
  VOP32("vfadd.vf v3, v1, %[s]", s);    put_f(h, T_VFADD_VF_S, of, VL);
  VOP32("vfadd.vv v3, v1, v2", s);      put_f(h, T_VFADD_VV_S, of, VL);
  VOP32("vfmv.v.f v3, %[s]", s);        put_f(h, T_VFMV_V_F_S, of, VL);
  VOP32("vfmin.vf v3, v1, %[s]", s);    put_f(h, T_VFMIN_VF_S, of, VL);
  VOP32("vfmin.vv v3, v1, v2", s);      put_f(h, T_VFMIN_VV_S, of, VL);
  VOP32("vfsgnjn.vv v3, v1, v1", s);    put_f(h, T_VFSGNJN_VV_S, of, VL);
  VOP("e32", "m1", "vle32.v", "vse32.v", ix, fy, "vfcvt.f.x.v v3, v1", of, s);
  put_f(h, T_VFCVT_F_X_S, of, VL);
  asm volatile("vsetivli zero, 4, e32, m1, ta, ma\n"
               "vle32.v v1, (%[x])\n"
               "vfmv.f.s %[r], v1\n"
               : [r] "=f"(r) : [x] "r"(fx) : "v1", "memory");
  of[0] = r; put_f(h, T_VFMV_F_S_S, of, 1);
  asm volatile("vsetivli zero, 4, e32, m1, ta, ma\n"
               "vle32.v v1, (%[x])\n"
               "vle32.v v2, (%[y])\n"
               "vfredosum.vs v3, v1, v2\n"
               "vfmv.f.s %[r], v3\n"
               : [r] "=f"(r) : [x] "r"(fx), [y] "r"(fy) : "v1", "v2", "v3", "memory");
  of[0] = r; put_f(h, T_VFREDOSUM_S, of, 1);

  // Scalar FP on the same hart.
  float a = fx[1], c = fy[0];
  asm volatile("fmadd.s %0, %1, %2, %3" : "=f"(r) : "f"(s), "f"(a), "f"(c));
  of[0] = r; put_f(h, T_FMADD_S, of, 1);
  asm volatile("fmul.s %0, %1, %2" : "=f"(r) : "f"(s), "f"(a));
  of[0] = r; put_f(h, T_FMUL_S, of, 1);
  asm volatile("fadd.s %0, %1, %2" : "=f"(r) : "f"(s), "f"(a));
  of[0] = r; put_f(h, T_FADD_S, of, 1);

  // e64
  VOP64("vfmacc.vf v3, %[s], v1", sd);  put_d(h, T_VFMACC_VF_D, od, VL);
  VOP64("vfmacc.vv v3, v1, v1", sd);    put_d(h, T_VFMACC_VV_D, od, VL);
  VOP64("vfadd.vv v3, v1, v2", sd);     put_d(h, T_VFADD_VV_D, od, VL);
  VOP64("vfmul.vf v3, v1, %[s]", sd);   put_d(h, T_VFMUL_VF_D, od, VL);
  double ad = dx[1], cd = dy[0];
  asm volatile("fmadd.d %0, %1, %2, %3" : "=f"(rd) : "f"(sd), "f"(ad), "f"(cd));
  od[0] = rd; put_d(h, T_FMADD_D, od, 1);

  // e16
  VOP16("vfmacc.vf v3, %[s], v1", sh);  put_h(h, T_VFMACC_VF_H, oh, VL);
  VOP16("vfadd.vv v3, v1, v2", sh);     put_h(h, T_VFADD_VV_H, oh, VL);

  // Widening e32 -> e64: v1 = x (e32), v3 = y (e64)
  asm volatile("vsetivli zero, 4, e32, mf2, ta, ma\n"
               "vle32.v v1, (%[x])\n"
               "vle64.v v3, (%[y])\n"
               "vfwmacc.vf v3, %[s], v1\n"
               "vse64.v v3, (%[o])\n"
               : : [o] "r"(od), [x] "r"(fx), [y] "r"(dy), [s] "f"(s) : "v1", "v3", "memory");
  put_d(h, T_VFWMACC_VF_S, od, VL);

  asm volatile("fence" ::: "memory");
}

void __main(void)
{
  unsigned h = hartid();
  if (h != ROCKET_HART) { for (;;) asm volatile("wfi"); }
  while (go != GO_MAGIC) ;
  asm volatile("fence" ::: "memory");
  probe(h);
  done[h] = 1;
  asm volatile("fence" ::: "memory");
  for (;;) asm volatile("wfi");
}

static uint64_t expected_bits(int t, int i)
{
  if (i >= nelems(t)) return 0;
  double e = expected[t][i];
  switch (ewidth(t)) {
  case 8: return bits_d(e);
  case 2: return bits_h((_Float16)e);
  default: return bits_f((float)e);
  }
}

int main(void)
{
  done[0] = done[ROCKET_HART] = 0;
  asm volatile("fence" ::: "memory");
  go = GO_MAGIC;
  asm volatile("fence" ::: "memory");

  probe(0);

  uint64_t t0 = cycles();
  while (!done[ROCKET_HART]) {
    if (cycles() - t0 > TIMEOUT_CYCLES) break;
  }
  asm volatile("fence" ::: "memory");

  // Printing is slow in simulation (HTIF), so print only the mismatches.
  int fails = 0;
  if (!done[ROCKET_HART]) {
    printf("FAIL: hart %d did not finish\n", ROCKET_HART);
    fails++;
  }
  for (int t = 0; t < NTESTS; t++) {
    int ok2 = 1, ok0 = 1;
    for (int i = 0; i < nelems(t); i++) {
      ok2 &= res[ROCKET_HART][t][i] == expected_bits(t, i);
      ok0 &= res[0][t][i] == expected_bits(t, i);
    }
    fails += !ok2 + !ok0;
    if (ok2 && ok0) continue;
    printf("FAIL: %s: hart 2", names[t]);
    for (int i = 0; i < nelems(t); i++) printf(" %lx", res[ROCKET_HART][t][i]);
    printf(", hart 0");
    for (int i = 0; i < nelems(t); i++) printf(" %lx", res[0][t][i]);
    printf(", want");
    for (int i = 0; i < nelems(t); i++) printf(" %lx", expected_bits(t, i));
    printf("\n");
  }
  if (fails) {
    printf("rocket-vfp: %d checks FAILED\n", fails);
    return 1;
  }
  printf("rocket-vfp: all checks passed\n");
  return 0;
}
