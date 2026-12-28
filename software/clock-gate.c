// Tile clock gates and dividers set to their worst, and how the chip gets out
// of each without a reset. The gate and divider registers run on the uncore
// clock, so any bus master can undo a setting that stopped or slowed a tile.
// Hart 0 drives; harts 1 and 2 count a heartbeat in the SBUS scratchpad.
// Another hart stands in for the host, which reaches the same registers over
// serial TL.
//
//   1. Gate each of tiles 1 and 2: its heartbeat stops and the other's runs.
//      Ungate it: it runs again.
//   2. Hart 2 gates its own tile and stops. Hart 0 ungates it.
//   3. Tile 2's divider at /256, then back.
//   4. The uncore divider at /256 (the bus clock of the divider register
//      itself), then back to /1 through the slowed bus. The clock tap divider
//      at /256 too, for the harness's period monitor.
//   5. Tile 1 gated while hart 0 reads tile 1's TCM: the read waits until
//      hart 2 ungates the tile.
//
// Hart 0 times with its own cycle counter (mtime runs on the uncore clock)
// and keeps out of lines the other harts' caches hold, so a gated tile is
// never asked to give one up.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "mmio.h"

#define GATE(h) (0x100004UL + 4 * (h))
#define CLKDIV_UNCORE 0x120000UL
#define CLKDIV_TILE(h) (0x120004UL + 4 * (h))
#define CLKDIV_TAP 0x120010UL
#define TCM(h) (0x70000000UL + 0x20000UL * (h))

#define SPAD 0x580018000UL // inside the 128 KiB SBUS scratchpad
#define SLOT(n) ((volatile uint64_t *)(SPAD + 64 * (n)))
#define HB(h) SLOT(h)            // heartbeat of hart h (1, 2)
#define CMD2 SLOT(4)             // command to hart 2
#define SELF_GATE_DONE SLOT(5)   // hart 2's store to its own gate completed
#define UNGATE_DONE SLOT(6)      // hart 2 ungated tile 1
#define READY(h) SLOT(8 + (h))   // hart h is counting
#define START SLOT(12)           // hart 0 has cleared the other words

#define MAGIC 0x5eedc10c0de00000ULL
#define CMD_SELF_GATE (MAGIC | 1)
#define CMD_UNGATE_1_LATER (MAGIC | 2)
#define CMD_IDLE (MAGIC | 0)

#define CHIP_MHZ 500
#define US(n) ((uint64_t)(n) * CHIP_MHZ)
#define WINDOW US(10)
#define TCM_WORD 0x7c3a5a5a12345678ULL

// rdcycle() right after a load reads the counter before the load's data is
// back: the core waits for a load only where its result is used. A fence
// waits for every access before it.
static inline uint64_t cycle_after_accesses(void) {
  asm volatile("fence" ::: "memory");
  return rdcycle();
}

static void spin(uint64_t cycles) {
  uint64_t t = rdcycle();
  while (rdcycle() - t < cycles) {
  }
}

void __main(void) {
  uint64_t h = read_csr(mhartid);
  if (h != 1 && h != 2)
    for (;;) asm volatile("wfi");
  while (*START != MAGIC) {
  }
  *READY(h) = MAGIC;
  for (;;) {
    *HB(h) = *HB(h) + 1;
    if (h == 2) {
      uint64_t c = *CMD2;
      if (c == CMD_SELF_GATE) {
        *CMD2 = CMD_IDLE;
        reg_write32(GATE(2), 0);
        // Runs only if the store completes before the gate shuts, or once
        // the tile is ungated.
        *SELF_GATE_DONE = MAGIC;
      } else if (c == CMD_UNGATE_1_LATER) {
        *CMD2 = CMD_IDLE;
        spin(US(20));
        reg_write32(GATE(1), 1);
        (void)reg_read32(GATE(1));
        *UNGATE_DONE = MAGIC;
      }
    }
  }
}

static int fails = 0;
#define CHECK(cond, ...)            \
  do {                              \
    if (!(cond)) {                  \
      printf("FAIL: " __VA_ARGS__); \
      printf("\n");                 \
      fails++;                      \
    }                               \
  } while (0)

// Heartbeats of harts 1 and 2 over one window.
static void beats(uint64_t out[3]) {
  uint64_t a1 = *HB(1), a2 = *HB(2);
  spin(WINDOW);
  out[1] = *HB(1) - a1;
  out[2] = *HB(2) - a2;
}

int main(void) {
  uint64_t base[3], b[3];
  // The scratchpad powers up with arbitrary contents. Harts 1 and 2 wait for
  // START before they write anything.
  for (int i = 0; i < 12; i++) *SLOT(i) = 0;
  *CMD2 = CMD_IDLE;
  asm volatile("fence" ::: "memory");
  *START = MAGIC;
  uint64_t t = rdcycle();
  while ((*READY(1) != MAGIC || *READY(2) != MAGIC) && rdcycle() - t < US(200)) {
  }
  CHECK(*READY(1) == MAGIC && *READY(2) == MAGIC, "harts 1 and 2 never started");
  beats(base);
  printf("clock-gate: heartbeats per %u us: hart 1 %lu, hart 2 %lu\n", (unsigned)(WINDOW / CHIP_MHZ),
         base[1], base[2]);
  CHECK(base[1] > 4 && base[2] > 4, "a heartbeat is too slow to measure");

  // 1. Gate each tile from outside.
  for (int h = 1; h <= 2; h++) {
    int o = 3 - h;
    reg_write32(GATE(h), 0);
    CHECK(reg_read32(GATE(h)) == 0, "tile %d gate readback", h);
    spin(US(2));
    beats(b);
    printf("clock-gate: tile %d gated: hart %d %lu beats, hart %d %lu\n", h, h, b[h], o, b[o]);
    CHECK(b[h] == 0, "tile %d still ran with its gate shut", h);
    CHECK(b[o] * 2 > base[o], "tile %d slowed while tile %d was gated", o, h);
    reg_write32(GATE(h), 1);
    (void)reg_read32(GATE(h));
    spin(US(2));
    beats(b);
    printf("clock-gate: tile %d ungated: hart %d %lu beats\n", h, h, b[h]);
    CHECK(b[h] * 2 > base[h], "tile %d did not resume after ungating", h);
  }

  // 2. Hart 2 gates itself.
  *CMD2 = CMD_SELF_GATE;
  spin(US(5));
  beats(b);
  printf("clock-gate: hart 2 gated its own tile: %lu beats, gate reads %lu, its store %s\n", b[2],
         (uint64_t)reg_read32(GATE(2)), *SELF_GATE_DONE == MAGIC ? "completed" : "pending");
  CHECK(b[2] == 0, "hart 2 kept running after gating itself");
  reg_write32(GATE(2), 1);
  (void)reg_read32(GATE(2));
  spin(US(2));
  beats(b);
  printf("clock-gate: hart 0 ungated tile 2: %lu beats, its store %s\n", b[2],
         *SELF_GATE_DONE == MAGIC ? "completed" : "pending");
  CHECK(b[2] * 2 > base[2], "hart 2 did not resume");
  CHECK(*SELF_GATE_DONE == MAGIC, "hart 2's store to its own gate never completed");

  // 3. Tile 2 at /256, the divider's slowest.
  reg_write32(CLKDIV_TILE(2), 255);
  CHECK(reg_read32(CLKDIV_TILE(2)) == 255, "tile 2 divider readback");
  spin(US(4));
  beats(b);
  printf("clock-gate: tile 2 at /256: %lu beats\n", b[2]);
  CHECK(b[2] * 8 < base[2], "tile 2 was not slowed by /256");
  reg_write32(CLKDIV_TILE(2), 0);
  (void)reg_read32(CLKDIV_TILE(2));
  spin(US(10)); // the slowed tile finishes its current divided period
  beats(b);
  printf("clock-gate: tile 2 back to /1: %lu beats\n", b[2]);
  CHECK(b[2] * 2 > base[2], "tile 2 did not return to full speed");

  // 4. The uncore, and with it the bus to the divider, at /256, then back.
  // Hart 0's next accesses run on the slowed bus; no prints while divided.
  reg_write32(CLKDIV_TAP, 255);
  (void)reg_read32(CLKDIV_TAP);
  spin(US(6)); // a few clock_tap periods at /256 for the period monitor
  uint64_t t0 = cycle_after_accesses();
  reg_write32(CLKDIV_UNCORE, 255);
  uint32_t slow = reg_read32(CLKDIV_UNCORE);
  uint64_t t1 = cycle_after_accesses();
  reg_write32(CLKDIV_UNCORE, 0);
  uint32_t fast = reg_read32(CLKDIV_UNCORE);
  uint64_t t2 = cycle_after_accesses();
  reg_write32(CLKDIV_TAP, 0);
  (void)reg_read32(CLKDIV_TAP);
  spin(US(2));
  printf("clock-gate: uncore /256: write and readback %lu cycles; back to /1 through the slow bus "
         "in %lu cycles (readbacks %u, %u)\n", t1 - t0, t2 - t1, slow, fast);
  CHECK(slow == 255 && fast == 0, "uncore divider readback");
  // A control-bus round trip is a few bus cycles: at /256, microseconds.
  CHECK(t2 - t1 > US(2), "the restore did not run on a slowed bus");
  beats(b);
  printf("clock-gate: after the uncore restore: hart 1 %lu, hart 2 %lu beats\n", b[1], b[2]);
  CHECK(b[1] * 2 > base[1] && b[2] * 2 > base[2], "a hart is still slow after the uncore restore");

  // 5. A read of a gated tile's TCM waits for the gate, which another master
  // opens.
  reg_write64(TCM(1), TCM_WORD);
  (void)reg_read64(TCM(1));
  reg_write32(GATE(1), 0);
  (void)reg_read32(GATE(1));
  spin(US(2));
  *UNGATE_DONE = 0;
  *CMD2 = CMD_UNGATE_1_LATER;
  uint64_t t3 = cycle_after_accesses();
  uint64_t v = reg_read64(TCM(1));
  uint64_t t4 = cycle_after_accesses();
  int ungated_first = *UNGATE_DONE == MAGIC || reg_read32(GATE(1)) == 1;
  printf("clock-gate: read of gated tile 1's TCM took %lu us (hart 2 ungates after 20 us); read %lx\n",
         (t4 - t3) / CHIP_MHZ, v);
  CHECK(v == TCM_WORD, "tile 1's TCM read %lx", v);
  CHECK(t4 - t3 >= US(18), "the TCM read did not wait for the gate");
  CHECK(ungated_first, "the TCM read completed with tile 1 still gated");
  spin(US(2));
  beats(b);
  CHECK(b[1] * 2 > base[1], "hart 1 did not resume");

  if (fails) {
    printf("clock-gate: %d checks FAILED\n", fails);
    return 1;
  }
  printf("clock-gate: all checks passed\n");
  return 0;
}
