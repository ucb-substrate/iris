// What multihart-vme-gemm.c (int8) and multihart-vme-mxfp8-gemm.c (MXFP8) share:
// a GEMM split by rows of C over both Iris Shuttle tiles (harts 0 and 1), each
// on its own VME unit, with its operands and its rows of C in its own tile's
// TCM; the pieces of their kernel; and the harness that times and checks it.
//
// The kernels use the schedule of saturn-vectors' vme-fused-gemm-transpose-dbuf
// vme_gemm_2x1_kbias_pk_u2 ("pk"): A^T packed so one vl8re8.v loads a k-step,
// operands double-buffered by step parity, and 2TE x TE blocks of C alternating
// between tile pairs, one block read out while the next accumulates.
//
// pk should only be used with operands in TCM. It streams a k-step of A and B
// per sf.mm pair; from DRAM (M = N = 128) the arrays thrash the caches and it is
// slower than the 2x2 kernels at every K (int8 at K = 512: 38% of peak against
// 65%). From TCM it is 1.35-1.67x faster than 2x2 for K = 64..256 and reaches
// 84-94% of peak at K = 128..256 (vme-mxfp8-gemm fp8pk / mxfp8pk).
//
// TCM limits (128 KB per tile, TE = 32). A hart's share, R = M/2 rows of C by
// N, takes about 4RN (C) + RK (packed A^T) + KN (B) bytes, plus 4N (int8 bias
// rows) or (R + N)K/32 (MX scales): K <= (128 KB - 4RN) / (R + N). For K a
// multiple of 32:
//   M = 256, N = 192 (the default, 12 blocks per hart)  K <= 96
//   M = 256, N = 128 (8 blocks per hart)                 K <= 224
//   M = 128, N = 192 (6 blocks per hart)                 K <= 288
// main() stops if a share doesn't fit. The one-core run does all of C in one
// call if it fits one TCM, otherwise one call per share.
//
// -DB_IN_L2: both harts read the one B in DRAM through the shared L2 (512 KB)
// instead of each copying it into its TCM, which leaves K <= (128 KB - 4RN) / R:
//   M = 256, N = 192   K <= 224        M = 128, N = 192   K <= 1120
//
// Two-core wall time on the RTL (IrisConfig, scale-only MxScale), in cycles and
// % of the two OPUs' 512 MACs/cycle; speedup over one core 1.84-1.97x in all:
//   M x N x K       B in   int8          MXFP8
//   256x192x64      TCM    11673  53%    11613  53%
//   256x192x64      L2     10412  59%    10505  58%
//   256x192x128     L2     15906  77%    16434  75%
//   256x192x224     L2     25954  83%    27098  79%
//   128x192x128     TCM     8698  71%     8563  72%
//   128x192x128     L2      8457  72%     8704  71%
//   128x192x256     TCM    13659  90%    14548  84%
//   128x192x256     L2     14852  83%    15867  77%
// K sets the utilization. B in the L2 is faster at K = 64 (B's loads leave
// the TCM for A and C) and 8-9% slower at K = 256, but allows the larger K.
//
// Hart 0 runs the GEMM alone, then both harts run their halves at once. Each
// timed call follows a warm-up call and ends with a fence. The two-core time is
// hart 0's, from releasing hart 1 to seeing it finish. Each hart checks its rows
// of both results against an RVV reference. Hart 2 (Rocket) parks in wfi, hart
// 1 enters through __main(), and every wait is bounded.
//
// -DPROFILE, to find where a run stops: each hart records its phase (inputs,
// setup, warm-up, timed, ...), the cycle it entered it and a count its loops
// bump (the kernel per block, make_inputs per k, check per row). Hart 0 prints
// each phase as it enters it. A waiting hart prints the other's record each
// WATCHDOG_CYCLES it doesn't move, and gives up after TIMEOUT_CYCLES without
// it moving (rather than TIMEOUT_CYCLES in all); hart 1 giving up on hart 0
// ends the run (exit 3), so a hang reports where it is instead of running on.
// Hart 0 prints hart 1's phases at the end. The per-block count is a store in
// the timed call, so time without it.
//
// The including program defines PROG, KERNEL_NAME, PK_MM_F3 (sf.mm's funct3)
// and VME_MSETMTYPEI_MM (sf.mm's matrix type), and the hooks declared below.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include <riscv_vector.h>
#include "vme_gemm.h"

#define NWORKERS 2            // harts 0 and 1, the Shuttle tiles
#define MARCHID_SHUTTLE 34

#ifndef M_BLOCKS
#define M_BLOCKS 4            // M = M_BLOCKS * 2 * TE, split evenly over the harts
#endif
#ifndef N_BLOCKS
#define N_BLOCKS 3            // N = N_BLOCKS * 2 * TE
#endif
#ifndef K_DIM
#define K_DIM 64
#endif
#ifndef MAX_TE
#define MAX_TE 32             // Iris: VLEN = 256
#endif
#ifndef PK_U
#define PK_U 2                // readout row pairs per slot
#endif
#define MAX_M (M_BLOCKS * 2 * MAX_TE)
#define MAX_N (N_BLOCKS * 2 * MAX_TE)

#if M_BLOCKS % NWORKERS
#error "M_BLOCKS must split evenly over the harts"
#endif
#if PK_U != 1 && PK_U != 2 && PK_U != 4
#error "PK_U must be 1, 2 or 4"
#endif

// IrisConfig's WithTCM: 128 KB per tile, tile h's at TCM_BASE + h * TCM_SIZE
#define TCM_BASE 0x70000000ul
#define TCM_SIZE (128ul << 10)

#ifndef TIMEOUT_CYCLES
#define TIMEOUT_CYCLES 5000000ull   // per wait; raise it for large K (input generation)
#endif
#define LINE __attribute__((aligned(64)))
#define NOINLINE __attribute__((noinline))
#define ALWAYS_INLINE inline __attribute__((always_inline))
#define STR_(x) #x
#define STR(x) STR_(x)

#ifdef GEMM_IN_DRAM
static uint8_t arena[NWORKERS][TCM_SIZE] LINE;
static uint8_t* hart_mem(unsigned h) { return arena[h]; }
#define MEM_NAME "DRAM"
#else
static uint8_t* hart_mem(unsigned h) { return (uint8_t*)(TCM_BASE + h * TCM_SIZE); }
#define MEM_NAME "its own TCM"
#endif
#ifdef B_IN_L2
#define B_NAME ", B shared through the L2"
#else
#define B_NAME ""
#endif

static size_t align64(size_t x) { return (x + 63) & ~(size_t)63; }

static void copy_u8(uint8_t* dst, const uint8_t* src, size_t n) {
  for (size_t vl; n > 0; n -= vl, src += vl, dst += vl) {
    vl = __riscv_vsetvl_e8m8(n);
    __riscv_vse8_v_u8m8(dst, __riscv_vle8_v_u8m8(src, vl), vl);
  }
}

static void fill_u32(uint32_t* p, uint32_t x, size_t n) {
  for (size_t vl; n > 0; n -= vl, p += vl) {
    vl = __riscv_vsetvl_e32m8(n);
    __riscv_vse32_v_u32m8(p, __riscv_vmv_v_x_u32m8(x, vl), vl);
  }
}

// ---------------------------------------------------------------------------
// Kernel pieces

// The block being read out: row r of its upper and lower tiles go to C rows
// m0 + r and m0 + te + r
typedef struct {
  uint32_t* dstu;  // C row of the upper tile's next row
  uint32_t* dstl;  // C row of the lower tile's next row
  size_t tssu, tssl;
  size_t left;     // rows per tile still to read out
} drain2_t;

static inline void drain2_start(drain2_t* d, uint32_t* c, size_t tile, size_t te, size_t N) {
  d->dstu = c;
  d->dstl = c + te * N;
  d->tssu = vme_tss(tile, VME_TSS_ROW, 0);
  d->tssl = vme_tss(tile + 1, VME_TSS_ROW, 0);
  d->left = te;
}

// (under e32w1) n more rows of one tile, two at a time
static ALWAYS_INLINE void drain_tile2(uint32_t** dst, size_t* tss, size_t n, size_t N) {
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

// (under e32w1) what the readout slots didn't get to
static ALWAYS_INLINE void drain2_rest(drain2_t* d, size_t N) {
  drain_tile2(&d->dstu, &d->tssu, d->left, N);
  drain_tile2(&d->dstl, &d->tssl, d->left, N);
  d->left = 0;
}

// sf.msetmtypei e32w1, for the readout
#define VME_MSETMTYPEI_E32W1 "0x88407057 | (1 << 15) | (2 << 23)"

// One k-step: its two sf.mm (A from v0-v7 / v8-v15 and B from the even / odd
// registers of v16-v23, by step parity), the loads of the step after next into
// the registers just read, and a readout slot of PK_U row pairs every g steps.
#define PK_MM(UP, DN, AU, AD, B)                                                              \
    ".insn r 0x77, " PK_MM_F3 ", 0x79, " UP ", " B ", " AU "\n\t"                            \
    ".insn r 0x77, " PK_MM_F3 ", 0x79, " DN ", " B ", " AD "\n\t"
#define PK_MM0(UP, DN) PK_MM(UP, DN, "x0", "x1", "x16")
#define PK_MM1(UP, DN) PK_MM(UP, DN, "x8", "x9", "x17")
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
// sf.msetmtypei once per type change (the RTL derives vlmul from the new SEW);
// Spike needs it twice: -DPK_MTYPE_TWICE
#ifdef PK_MTYPE_TWICE
#define PK_MTYPE(T) ".insn 4, " T "\n\t" ".insn 4, " T "\n\t"
#else
#define PK_MTYPE(T) ".insn 4, " T "\n\t"
#endif
#define PK_SLOT(PAIRS)                                                                        \
    PK_MTYPE(VME_MSETMTYPEI_E32W1)                                                            \
    ".insn r 0x57, 7, 0x44, x0, %[te], x0\n\t"                    /* sf.msettn te */          \
    PAIRS                                                                                     \
    PK_MTYPE(VME_MSETMTYPEI_MM)                                                               \
    ".insn r 0x57, 7, 0x44, x0, %[te], x0\n\t"                    /* sf.msettn te */          \
    ".insn r 0x57, 7, 0x44, x0, %[te], x1\n\t"                    /* sf.msettm te */          \
    ".insn r 0x57, 7, 0x44, x0, %[four], x2\n\t"                  /* sf.msettk 4 */
// cd counts down to the slot; it reads out U pairs if d's block has rows left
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

// ---------------------------------------------------------------------------
// Results and checking

typedef struct {
  uint64_t count;    // mismatching elements
  uint64_t row, col; // the first one
  uint32_t got, want;
} mism_t;

typedef struct {
  uint64_t marchid, te;
  uint64_t fail;          // nonzero: this hart gave up (FAIL_*)
  uint64_t cycles;        // its timed call in the two-core run
  uint64_t bcopy_bad;     // bytes of its copy of B that differ from B
  mism_t dual;            // its rows of the two-core result
  mism_t single;          // the same rows of the one-core result
} LINE hart_result_t;
static hart_result_t result[NWORKERS];
static uint32_t c_single[MAX_M * MAX_N] LINE;   // the one-core result

#define FAIL_TIMEOUT 1
#define FAIL_TE 2

static ALWAYS_INLINE void
note(mism_t* s, vuint32m8_t want, const uint32_t* got, size_t m, size_t n, size_t vl) {
  vbool4_t ne = __riscv_vmsne_vv_u32m8_b4(__riscv_vle32_v_u32m8(got, vl), want, vl);
  unsigned long cnt = __riscv_vcpop_m_b4(ne, vl);
  if (cnt == 0) return;
  if (s->count == 0) {
    long f = __riscv_vfirst_m_b4(ne, vl);
    s->row = m;
    s->col = n + f;
    s->got = got[f];
    s->want = __riscv_vmv_x_s_u32m8_u32(__riscv_vslidedown_vx_u32m8(want, f, vl));
  }
  s->count += cnt;
}

static uint64_t count_ne_u8(const uint8_t* a, const uint8_t* b, size_t n) {
  uint64_t bad = 0;
  for (size_t i = 0, vl; i < n; i += vl) {
    vl = __riscv_vsetvl_e8m8(n - i);
    bad += __riscv_vcpop_m_b1(__riscv_vmsne_vv_u8m8_b1(__riscv_vle8_v_u8m8(a + i, vl),
                                                       __riscv_vle8_v_u8m8(b + i, vl), vl), vl);
  }
  return bad;
}

// ---------------------------------------------------------------------------
// The program's hooks

// Writes the inputs (in DRAM)
static void make_inputs(size_t M, size_t N, size_t K);
// Lays out hart h's share of C's rows [r0, r0 + rows) from hart_mem(h) and, if
// fill, fills its operands; returns the bytes it takes
static size_t setup(unsigned h, size_t r0, size_t rows, size_t M, size_t N, size_t K, size_t te, int fill);
// The kernel on hart h's share; returns its rows of C
static uint32_t* run(unsigned h, size_t N, size_t K, size_t te);
// Checks hart h's rows of its result and of c_single into r
static void check(unsigned h, size_t M, size_t N, size_t K, hart_result_t* r);

// ---------------------------------------------------------------------------
// Harness. Hart 0 releases steps through `go` (GO_TAG | step, so garbage read
// before hart 0 clears BSS isn't a step); hart 1 reports its steps in `ack`.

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

#ifdef PROFILE
#ifndef WATCHDOG_CYCLES
#define WATCHDOG_CYCLES 1000000ull
#endif
enum { PH_INPUTS, PH_SETUP, PH_WARMUP, PH_TIMED, PH_COPY, PH_WAIT, PH_CHECK, PH_END };
static const char* const ph_name[] = { "inputs", "setup", "warm-up", "timed", "copy", "wait for step", "check", "end" };
typedef struct { volatile uint64_t cores, phase, arg, t, n; } LINE prof_t;
static prof_t prof[NWORKERS];
#define PROF_LOG 16
static uint64_t prof_log[NWORKERS][PROF_LOG][4];   // cores, phase, arg, t
static uint64_t prof_logged[NWORKERS];
static volatile int print_lock;
static void lock_print(void) { while (__atomic_exchange_n(&print_lock, 1, __ATOMIC_ACQUIRE)) ; }
static void unlock_print(void) { __atomic_store_n(&print_lock, 0, __ATOMIC_RELEASE); }
#define SAY(...) do { lock_print(); printf(__VA_ARGS__); unlock_print(); } while (0)
static void say_prof(const char* who, unsigned h, uint64_t now) {
  prof_t* p = &prof[h];
  SAY("prof: %s: hart %u @%lu: %lu-core %s %lu, count %lu, %lu cycles in\n", who, h, now,
      p->cores, p->phase < PH_END + 1 ? ph_name[p->phase] : "?", p->arg, p->n, now - p->t);
}
// Hart h enters `phase` (arg: its rows' r0, or the step it waits for)
static void prof_enter(unsigned h, uint64_t phase, uint64_t arg) {
  prof_t* p = &prof[h];
  uint64_t t = cycles();
  p->phase = phase; p->arg = arg; p->n = 0; p->t = t;
  if (prof_logged[h] < PROF_LOG) {
    uint64_t* e = prof_log[h][prof_logged[h]++];
    e[0] = p->cores; e[1] = phase; e[2] = arg; e[3] = t;
  }
  if (h == 0) SAY("prof: hart 0 @%lu: %lu-core %s %lu\n", t, p->cores, ph_name[phase], arg);
}
#define PROF(h, phase, arg) prof_enter(h, phase, arg)
#define PROF_CORES(h, c) (prof[h].cores = (c))
#define PROF_TICK() (prof[read_csr(mhartid) & 1].n++)
#else
#define PROF(h, phase, arg) ((void)0)
#define PROF_CORES(h, c) ((void)0)
#define PROF_TICK() ((void)0)
#endif

// Waits until *p == v (exact) or *p >= v; returns 0 after TIMEOUT_CYCLES (with
// PROFILE: TIMEOUT_CYCLES without the other hart moving)
static int wait_for(volatile uint64_t* p, uint64_t v, int exact) {
  uint64_t t0 = cycles();
#ifdef PROFILE
  unsigned me = read_csr(mhartid) & 1;
  prof_t* o = &prof[!me];
  uint64_t lt = o->t, ln = o->n, moved = t0, said = t0;
  while (exact ? *p != v : *p < v) {
    uint64_t now = cycles();
    if (o->t != lt || o->n != ln) { lt = o->t; ln = o->n; moved = said = now; }
    else if (now - said > WATCHDOG_CYCLES) { said = now; say_prof(me ? "hart 1 waiting" : "hart 0 waiting", !me, now); }
    if (now - moved > TIMEOUT_CYCLES) {
      say_prof(me ? "hart 1 gave up" : "hart 0 gave up", !me, now);
      return 0;
    }
  }
#else
  while (exact ? *p != v : *p < v)
    if (cycles() - t0 > TIMEOUT_CYCLES) return 0;
#endif
  fence();
  return 1;
}

static void post(uint64_t step) { fence(); ack = step; }                              // hart 1
static int worker_sync(uint64_t step) { post(step); PROF(1, PH_WAIT, step); return wait_for(&go, GO_TAG | step, 1); }
static int wait_worker(uint64_t step) { PROF(0, PH_WAIT, step); return wait_for(&ack, step, 0); }  // hart 0
static void release(uint64_t step) { fence(); go = GO_TAG | step; }

// mstatus bits 29-30, as saturn-vectors' benchmark crt.S sets them
static void enable_units(void) { set_csr(mstatus, 0x60000000ul); }

static uint64_t xorshift64s(uint64_t* s) {
  *s ^= *s >> 12; *s ^= *s << 25; *s ^= *s >> 27;
  return *s * 0x2545f4914f6cdd1dull;
}

static void sizes(size_t te, size_t* M, size_t* N) {
  *M = M_BLOCKS * 2 * te;
  *N = N_BLOCKS * 2 * te;
}

// Sets up hart h's share and warms it up, then poisons its rows of C; returns them
static uint32_t* prepare(unsigned h, size_t r0, size_t rows, size_t M, size_t N, size_t K, size_t te) {
  PROF(h, PH_SETUP, r0);
  setup(h, r0, rows, M, N, K, te, 1);
  PROF(h, PH_WARMUP, r0);
  uint32_t* c = run(h, N, K, te);
  fill_u32(c, 0xdeadbeef, rows * N);
  fence();
  return c;
}

static uint64_t timed(unsigned h, size_t N, size_t K, size_t te) {
  PROF(h, PH_TIMED, 0);
  uint64_t t0 = cycles();
  run(h, N, K, te);
  fence();
  return cycles() - t0;
}

// Hart 1: its half, timed, then its check
static void worker(void) {
  hart_result_t* r = &result[1];
  enable_units();
  if (!wait_for(&go, GO_TAG | STEP_START, 1)) {         // hart 0 is gone
#ifdef PROFILE
    lock_print();                                        // ends the run, keeping the lock
    exit(3);
#endif
    return;
  }
  PROF_CORES(1, 2);
  r->marchid = read_csr(marchid);
  size_t te = vme_vsettnt_e32w1((size_t)-1), M, N, K = K_DIM;
  r->te = te;
  if (te != shared_te) { r->fail = FAIL_TE; post(STEP_CHECKED); return; }
  sizes(te, &M, &N);
  prepare(1, M / 2, M / 2, M, N, K, te);
  if (!worker_sync(STEP_RUN)) { r->fail = FAIL_TIMEOUT; post(STEP_CHECKED); return; }
  r->cycles = timed(1, N, K, te);
  post(STEP_DONE);
  PROF(1, PH_CHECK, 0);
  check(1, M, N, K, r);
  PROF(1, PH_END, 0);
  post(STEP_CHECKED);
}

void __main(void) {
  if (read_csr(mhartid) == 1) worker();
  for (;;) asm volatile("wfi");
}

static int fails = 0;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void) {
  enable_units();
  size_t te = vme_vsettnt_e32w1((size_t)-1), M, N, K = K_DIM;
  sizes(te, &M, &N);
  printf(PROG ": %s on harts 0 and 1, TE=%lu M=%lu N=%lu K=%lu, each hart's operands and C in %s" B_NAME "\n",
         KERNEL_NAME, te, M, N, K, MEM_NAME);
  if (te > MAX_TE || te != read_csr(vlenb)) {
    printf(PROG ": TE %lu needs MAX_TE >= TE and TE = VLEN/8 (%lu)\n", te, read_csr(vlenb));
    return 1;
  }
  PROF_CORES(0, 1);
  PROF(0, PH_INPUTS, 0);
  make_inputs(M, N, K);
  for (int h = 0; h < NWORKERS; h++) result[h] = (hart_result_t){ 0 };
  ack = 0;
  shared_te = te;
  fence();

  size_t share = setup(0, 0, M / NWORKERS, M, N, K, te, 0);
  if (share > TCM_SIZE) {
    printf(PROG ": a hart's %lu rows need %lu bytes, more than the %lu-byte TCM\n", M / NWORKERS, share, TCM_SIZE);
    return 1;
  }

  // One core: hart 0 alone, all of C in one call if it fits, else one per share
  int passes = setup(0, 0, M, M, N, K, te, 0) > TCM_SIZE ? NWORKERS : 1;
  uint64_t single_cycles = 0;
  for (int p = 0; p < passes; p++) {
    size_t rows = M / passes, r0 = p * rows;
    uint32_t* c = prepare(0, r0, rows, M, N, K, te);
    single_cycles += timed(0, N, K, te);
    PROF(0, PH_COPY, r0);
    copy_u8((uint8_t*)(c_single + r0 * N), (const uint8_t*)c, rows * N * sizeof(uint32_t));
  }

  // Two cores: hart 0 rows [0, M/2), hart 1 rows [M/2, M)
  PROF_CORES(0, 2);
  result[0].marchid = read_csr(marchid);
  result[0].te = te;
  release(STEP_START);
  prepare(0, 0, M / 2, M, N, K, te);
  uint64_t wall = 0;
  int ok = wait_worker(STEP_RUN);
  if (ok) {
    uint64_t t_go = cycles();
    release(STEP_RUN);
    result[0].cycles = timed(0, N, K, te);
    ok = wait_worker(STEP_DONE);
    wall = cycles() - t_go;
  }
  PROF(0, PH_CHECK, 0);
  check(0, M, N, K, &result[0]);
  if (ok) ok = wait_worker(STEP_CHECKED);
  PROF(0, PH_END, 0);
  CHECK(ok, "hart 1 did not reach step %lu", ack + 1);
#ifdef PROFILE
  for (uint64_t i = 0; i < prof_logged[1] && i < PROF_LOG; i++)
    printf("prof: hart 1 @%lu: %lu-core %s %lu\n", prof_log[1][i][3], prof_log[1][i][0],
           ph_name[prof_log[1][i][1]], prof_log[1][i][2]);
#endif

  uint64_t macs = (uint64_t)M * N * K, x100 = wall ? single_cycles * 100 / wall : 0;
  printf("one core  (hart 0, rows 0..%lu%s): %lu cycles, %lu MACs/cycle\n",
         M - 1, passes > 1 ? ", in passes" : "", single_cycles, macs / single_cycles);
  for (int h = 0; h < NWORKERS; h++)
    printf("two cores (hart %d, rows %lu..%lu): %lu cycles\n", h, h * M / 2, (h + 1) * M / 2 - 1, result[h].cycles);
  printf("two cores, wall (hart 0 releasing hart 1 to seeing it finish): %lu cycles, %lu MACs/cycle\n",
         wall, wall ? macs / wall : 0);
  printf("speedup %lu.%02lux\n", x100 / 100, x100 % 100);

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
    printf(PROG ": %d checks FAILED\n", fails);
    return 1;
  }
  printf(PROG ": all checks passed\n");
  return 0;
}
