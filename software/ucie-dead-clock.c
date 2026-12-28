// A UCIe register access whose clock is not running, seen from the SoC: what
// hangs, what still answers, and how the hang ends without a chip reset.
//
// The harness leaves link 0's clock bumps undriven and starts its PHY test
// bypass clock (`digitalBypassClk`) late, as a bench that turns that clock on
// after power-up. Link 1 has all its clocks from the start.
//
//   1. Hart 0 finds link 0's PHY test clock stopped from the clock meters, on
//      the chip clock, and releases link 0's UCIE_RST anyway.
//   2. Hart 2 reads link 0's PhyTest window. The read cannot complete.
//   3. Hart 1 reads the other control-bus devices one at a time, then link
//      0's clock registers, which sit behind hart 2's read in the link's
//      register port.
//   4. Hart 0 reads the control bus again with both reads stuck.
//   5. The PHY test clock starts. Both stuck reads complete, and link 0's
//      PhyTest window answers.
//
// Hart 0 times everything with its own cycle counter: the CLINT is on the
// control bus, which a stuck read could block. The harts talk through the
// SBUS scratchpad, which no cache holds.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "mmio.h"
#include "ucie.h"

#define UCIE0 0x200000UL
#define UCIE1 0x220000UL
#define SPAD 0x580010000UL
#define CLINT_MTIME 0x200bff8UL
#define CLKDIV_UNCORE 0x120000UL
#define GATER_TILE0 0x100004UL
#define CHIP_ID 0x4080UL
#define UART_TXCTRL 0x10020008UL
#define BOOTROM 0x10000UL

#define CHIP_MHZ 500
#define US(n) ((uint64_t)(n) * CHIP_MHZ)

// Scratchpad words, 64 bytes apart.
#define SLOT(n) ((volatile uint64_t *)(SPAD + 64 * (n)))
#define H2_GO SLOT(0)
#define H2_ISSUED SLOT(1)
#define H2_DONE SLOT(2)
#define H2_VALUE SLOT(3)
#define H1_GO SLOT(4)
#define H1_PROGRESS SLOT(5) // probes issued so far
#define H1_DONE(k) SLOT(8 + 2 * (k))
#define H1_VALUE(k) SLOT(9 + 2 * (k))
// The scratchpad powers up with arbitrary contents, so a start flag is a
// magic value hart 0 writes after it has cleared the other words.
#define GO 0x60d0c10c60d0c10cULL

struct probe {
  const char *what;
  uintptr_t addr;
  int width; // bytes
};

// Hart 1's probes, in order. The last two are link 0's chip-clock blocks.
static const struct probe probes[] = {
    {"CLINT mtime", CLINT_MTIME, 8},
    {"uncore clock divider", CLKDIV_UNCORE, 4},
    {"tile 0 clock gate", GATER_TILE0, 4},
    {"router chip ID", CHIP_ID, 8},
    {"boot ROM", BOOTROM, 8},
    {"UART (periphery bus)", UART_TXCTRL, 4},
    {"link 1 clock meter", UCIE1 + UCIE_CLK_METER_PHY_TEST, 8},
    {"link 1 PhyTest window", UCIE1 + UCIE_TX_TEST_STATE, 8},
    {"link 1 controller window", UCIE1 + UCIE_CONTROLLER_RST, 8},
    {"link 0 raw-override registers", UCIE0 + UCIE_RST_RAW_SEL, 8},
    {"link 0 clock registers", UCIE0 + UCIE_RST, 8},
};
#define N_PROBES (sizeof(probes) / sizeof(probes[0]))
#define N_FREE 9 // probes before link 0's

static uint64_t rd(const struct probe *p) {
  return p->width == 8 ? reg_read64(p->addr) : reg_read32(p->addr);
}

static uint64_t meter_mhz(uintptr_t base, uint64_t reg) {
  return reg_read64(base + reg) * CHIP_MHZ / UCIE_CLK_METER_WINDOW_CYCLES;
}

static void spin(uint64_t cycles) {
  uint64_t t = rdcycle();
  while (rdcycle() - t < cycles) {
  }
}

// Waits for a scratchpad word to become nonzero; returns whether it did.
static int wait_set(volatile uint64_t *p, uint64_t cycles) {
  uint64_t t = rdcycle();
  while (*p == 0)
    if (rdcycle() - t > cycles) return 0;
  return 1;
}

void __main(void) {
  uint64_t h = read_csr(mhartid);
  if (h == 2) {
    while (*H2_GO != GO) {
    }
    *H2_ISSUED = rdcycle();
    uint64_t v = reg_read64(UCIE0 + UCIE_TX_TEST_STATE);
    *H2_VALUE = v;
    *H2_DONE = rdcycle() | 1;
  } else if (h == 1) {
    while (*H1_GO != GO) {
    }
    for (unsigned k = 0; k < N_PROBES; k++) {
      *H1_PROGRESS = k + 1;
      uint64_t v = rd(&probes[k]);
      *H1_VALUE(k) = v;
      *H1_DONE(k) = rdcycle() | 1;
    }
  }
  for (;;) asm volatile("wfi");
}

static int fails = 0;
#define CHECK(cond, ...)                \
  do {                                  \
    if (!(cond)) {                      \
      printf("FAIL: " __VA_ARGS__);     \
      printf("\n");                     \
      fails++;                          \
    }                                   \
  } while (0)

int main(void) {
  for (int i = 0; i < 64; i++) *SLOT(i) = 0;
  asm volatile("fence" ::: "memory");

  // 1. Link 0's clocks, from the meters on the chip clock.
  uint64_t pt0 = meter_mhz(UCIE0, UCIE_CLK_METER_PHY_TEST);
  uint64_t sb0 = meter_mhz(UCIE0, UCIE_CLK_METER_SB);
  uint64_t pt1 = meter_mhz(UCIE1, UCIE_CLK_METER_PHY_TEST);
  uint64_t sb1 = meter_mhz(UCIE1, UCIE_CLK_METER_SB);
  printf("dead-clock: meters: link 0 PHY test %lu MHz, sideband %lu MHz; link 1 %lu, %lu MHz\n",
         pt0, sb0, pt1, sb1);
  CHECK(pt0 == 0 && sb0 == 0, "link 0's meters read a clock with no bump clock driven");
  CHECK(pt1 > 0 && sb1 > 0, "link 1's meters read no clock");
  printf("dead-clock: link 0 raw-override select reads %lu, UCIE_RST %lu, before any UCIe clock\n",
         reg_read64(UCIE0 + UCIE_RST_RAW_SEL), reg_read64(UCIE0 + UCIE_RST));

  // Link 1 out of reset, and its PhyTest window, as a working reference.
  reg_write64(UCIE1 + UCIE_RST, 0);
  spin(US(2));
  printf("dead-clock: link 1 PhyTest window answers: TX test state %lu\n",
         reg_read64(UCIE1 + UCIE_TX_TEST_STATE));

  // Link 0 out of reset with no PHY test clock: its PHY test domain stays in
  // reset until that clock gives it three edges.
  reg_write64(UCIE0 + UCIE_RST, 0);

  // 2. Hart 2's read of link 0's PhyTest window.
  *H2_GO = GO;
  spin(US(10));
  CHECK(*H2_ISSUED != 0, "hart 2 never issued its read");
  CHECK(*H2_DONE == 0, "hart 2's read of the PhyTest window completed with no PHY test clock");
  printf("dead-clock: hart 2's read of link 0's PhyTest window is stuck\n");

  // 3. Hart 1's probes.
  *H1_GO = GO;
  if (!wait_set(H1_DONE(N_FREE - 1), US(100)) && *H1_PROGRESS > 0)
    printf("dead-clock: hart 1 stopped at probe %lu (%s)\n", *H1_PROGRESS - 1,
           probes[*H1_PROGRESS - 1].what);
  spin(US(10));
  for (unsigned k = 0; k < N_PROBES; k++) {
    int done = *H1_DONE(k) != 0;
    printf("dead-clock: while stuck, hart 1 read %-30s %s\n", probes[k].what,
           done ? "answered" : (*H1_PROGRESS > k ? "STUCK" : "not issued"));
    if (k < N_FREE) CHECK(done, "%s did not answer while link 0 was stuck", probes[k].what);
  }
  CHECK(*H1_PROGRESS == N_FREE + 1 && *H1_DONE(N_FREE) == 0,
        "link 0's raw-override registers answered while its PhyTest read was stuck");

  // 4. The control bus with two reads stuck in link 0's port.
  printf("dead-clock: with two reads stuck, hart 0 reads mtime %lu, divider %lu, link 1 meter %lu, "
         "link 1 TX test state %lu, chip ID %lu\n",
         reg_read64(CLINT_MTIME), (uint64_t)reg_read32(CLKDIV_UNCORE),
         reg_read64(UCIE1 + UCIE_CLK_METER_PHY_TEST), reg_read64(UCIE1 + UCIE_TX_TEST_STATE),
         reg_read64(CHIP_ID));
  uint64_t t_obs = rdcycle();
  CHECK(*H2_DONE == 0, "hart 2's read completed before the PHY test clock started");
  CHECK(*H1_DONE(N_FREE) == 0, "link 0's raw-override read completed before the clock started");
  printf("dead-clock: observed at cycle %lu; waiting for the PHY test clock\n", t_obs);

  // 5. The board starts the clock. Hart 0 only polls the scratchpad.
  int recovered = wait_set(H2_DONE, US(1000));
  uint64_t t_rec = rdcycle();
  CHECK(recovered, "hart 2's read never completed");
  int rest = wait_set(H1_DONE(N_PROBES - 1), US(20));
  CHECK(rest, "hart 1's reads of link 0's chip-clock registers never completed");
  printf("dead-clock: the stuck reads completed %lu us after the observation (hart 2 read %lu); "
         "hart 2 waited %lu us, hart 1 %lu us\n",
         (t_rec - t_obs) / CHIP_MHZ, *H2_VALUE, (*H2_DONE - *H2_ISSUED) / CHIP_MHZ,
         (*H1_DONE(N_FREE) - *H1_DONE(N_FREE - 1)) / CHIP_MHZ);
  CHECK(*H2_VALUE == 0, "link 0's TX test state read %lu, not its reset value 0", *H2_VALUE);
  CHECK(*H1_VALUE(N_PROBES - 1) == 0, "link 0's UCIE_RST read %lu, not 0", *H1_VALUE(N_PROBES - 1));

  // Link 0 now works: the meter sees its PHY test clock, the window answers.
  spin(US(5));
  pt0 = meter_mhz(UCIE0, UCIE_CLK_METER_PHY_TEST);
  uint64_t st = reg_read64(UCIE0 + UCIE_TX_TEST_STATE);
  printf("dead-clock: link 0 PHY test clock %lu MHz, TX test state %lu\n", pt0, st);
  CHECK(pt0 >= 450 && pt0 <= 550, "link 0's PHY test clock meters %lu MHz, not 500", pt0);

  if (fails) {
    printf("dead-clock: %d checks FAILED\n", fails);
    return 1;
  }
  printf("dead-clock: all checks passed\n");
  return 0;
}
