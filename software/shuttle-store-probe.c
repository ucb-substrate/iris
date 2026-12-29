// Two Shuttle harts racing on one cache line at a time: hart 0 stores to a line
// it holds clean and writable, with loads right behind the store, while hart 1
// loads that line, so the L2 probes hart 0's copy. A store like that only has
// to mark the line dirty, and the loads can hold that tag write off for a few
// cycles. The data cache must not answer the probe as clean in that gap, or the
// store is lost.
//
// Each round uses a fresh line (nothing has stored to it, so the L2 grants
// hart 0's first load a writable, clean copy) and moves hart 0's store about a
// cycle later against hart 1's load. Afterwards both harts must read the new
// value.
//
// The gap is only a few cycles wide, so the loads have to come one per cycle
// and each read the tags: every load has its own destination register (a
// repeated one stalls the pipeline) and a different line from the load before
// it (the same line again would skip the tag read).
//
// Hart 0 runs main() and is the only hart that prints or exits; hart 1 enters
// __main() (libgloss-htif's secondary-hart entry). Hart 2 parks. Every wait is
// bounded.

#include <stdint.h>
#include <stdio.h>
#include <riscv-pk/encoding.h>

// On the tapeout configuration the probe lands on the tag write at a delay of
// about 140; the sweep leaves about 100 on either side.
#ifndef FIRST_DELAY
#define FIRST_DELAY 50
#endif
#ifndef ROUNDS
#define ROUNDS 200
#endif
#define WARM_LINES 6
#define TIMEOUT_CYCLES 200000ull
#define NEW_VALUE(i) (0xa5a5000000000000ull | (uint64_t)(i))

#define LINE __attribute__((aligned(64)))

// Initialized, so the startup code's zeroing of .bss doesn't dirty them.
static volatile uint64_t line[ROUNDS][8] LINE = {{1}};
static volatile uint64_t warm[WARM_LINES][8] LINE = {{1}};
static volatile uint64_t turn LINE = 0;
static volatile uint64_t stored LINE = 0;
static volatile uint64_t checked LINE = 0;
static volatile uint64_t lost1 LINE = 0;

static int wait_for(volatile uint64_t *flag, uint64_t v)
{
  uint64_t t0 = read_csr(mcycle);
  while (*flag < v)
    if (read_csr(mcycle) - t0 > TIMEOUT_CYCLES) return 1;
  asm volatile("fence" ::: "memory");
  return 0;
}

static void set(volatile uint64_t *flag, uint64_t v)
{
  asm volatile("fence" ::: "memory");
  *flag = v;
}

void __main(void)
{
  if (read_csr(mhartid) != 1)
    for (;;) asm volatile("wfi");
  for (uint64_t i = 0; i < ROUNDS; i++) {
    while (turn < i + 1) ;
    (void)line[i][0];  // probes hart 0's copy
    while (stored < i + 1) ;
    asm volatile("fence" ::: "memory");
    if (line[i][0] != NEW_VALUE(i)) lost1++;
    set(&checked, i + 1);
  }
  for (;;) asm volatile("wfi");
}

int main(void)
{
  uint64_t lost0 = 0, first = ROUNDS;
  for (uint64_t i = 0; i < ROUNDS; i++) {
    (void)line[i][0];
    for (int w = 0; w < WARM_LINES; w++) (void)warm[w][0];
    set(&turn, i + 1);
    uint64_t delay = FIRST_DELAY + i;
    asm volatile(
        "  beqz %0, 2f\n"
        "1: addi %0, %0, -1\n"
        "  bnez %0, 1b\n"
        "2: sd %2, 0(%1)\n"
        "  ld t0, 0(%3)\n   ld t1, 64(%3)\n  ld t2, 128(%3)\n"
        "  ld t3, 192(%3)\n ld t4, 256(%3)\n ld t5, 320(%3)\n"
        "  ld t6, 0(%3)\n   ld a2, 64(%3)\n  ld a3, 128(%3)\n"
        "  ld a4, 192(%3)\n ld a5, 256(%3)\n ld a6, 320(%3)\n"
        : "+&r"(delay)
        : "r"(&line[i][0]), "r"(NEW_VALUE(i)), "r"(&warm[0][0])
        : "t0", "t1", "t2", "t3", "t4", "t5", "t6", "a2", "a3", "a4", "a5",
          "a6", "memory");
    set(&stored, i + 1);
    if (wait_for(&checked, i + 1)) {
      printf("FAIL: hart 1 stopped at round %lu\n", i);
      return 1;
    }
    if (line[i][0] != NEW_VALUE(i)) lost0++;
    if ((lost0 || lost1) && first == ROUNDS) first = i;
  }
  printf("shuttle-store-probe: %d rounds, stores lost: %lu seen by hart 0, %lu by hart 1\n",
         ROUNDS, lost0, lost1);
  if (lost0 || lost1) {
    printf("FAIL: the first lost store was round %lu\n", first);
    return 1;
  }
  printf("shuttle-store-probe: all checks passed\n");
  return 0;
}
