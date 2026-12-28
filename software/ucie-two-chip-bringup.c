// Two-chip UCIe bring-up the way the lab runs it: the host only loads this
// program over serial TL, and each chip's Rocket hart brings its links up
// itself with the generated helpers (ucie.h). The Shuttle harts take no part.
//
// Topology (IrisSpec's two-chip ring): chip 1's ucie1 is wired to chip 2's
// ucie0, and chip 2's ucie1 to chip 1's ucie0.
//
// On each chip, for both links:
//   1. Clocks off the PLLs, PLL8's lock found by software
//      (set_main_clk_locked), then the rate table for every rate, then the
//      ungate source to MMIO so a rate change during training waits on
//      software's lock check.
//   2. setup_ucie_digital_sw_trained(16 GT/s) on each link, with the forwarded
//      clock running throughout (UCIE_TX_CLK_DIRECT). A link needs both of its
//      ends brought up together, so chip 1 starts with ucie1 and chip 2 with
//      ucie0 (the pair wired together), then each does its other link. A chip
//      whose partner starts late keeps serving the trainer until it does.
//   3. Traffic through each router port in turn: this chip writes a pattern
//      into the other chip's DRAM and scratchpad, reads it back, and raises a
//      flag there; then it waits for the partner's flag and checks the
//      partner's pattern in its own memory.
//
// Hart 2 is the Rocket tile; harts 0 and 1 (Shuttle) park. Hart 2 prints and
// exits. Every wait is bounded.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "marchid.h"
#include "mmio.h"
#include "router.h"
#include "ucie.h"

#define UCIE0_REG_BASE 0x200000UL
#define UCIE1_REG_BASE 0x220000UL
#define SCRATCHPAD_BASE 0x580000000UL
#define OFFCHIP_OFFSET 0x800000000UL

#define ROCKET_HART 2

// The trained rate: 3 is 16 GT/s (PLL8 undivided)
#ifndef BRINGUP_RATE
#define BRINGUP_RATE 3
#endif

#define N_WORDS 8
#define FLAG_MAGIC 0xf1a9000000000000ULL
#define WAIT_POLLS 200000
// Times to wait again for a partner that starts late, each
// UCIE_LINK_UP_POLL_TRIES reads (a few seconds). The controller retries for
// some 12 s.
#define LATE_WAITS 3

// Inboxes the partner writes, one per router port, in DRAM and in the
// scratchpad; and the partner's flags, in the scratchpad.
static volatile uint64_t dram_inbox[2][N_WORDS] __attribute__((aligned(64)));
#define SPAD_INBOX(port) ((volatile uint64_t *)(SCRATCHPAD_BASE + 0x1000 + (port) * 0x100))
#define SPAD_FLAG(port) ((volatile uint64_t *)(SCRATCHPAD_BASE + 0x1800 + (port) * 0x40))

static uint64_t pattern(uint64_t from_chip, int port, int i)
{
  return 0x5a00000000000000ULL ^ (from_chip << 48) ^ ((uint64_t)port << 40) ^
         (0x0101010101ULL * (uint64_t)(i + 1));
}

static void *remote(volatile void *local, uint64_t chip)
{
  return (void *)((uintptr_t)local + OFFCHIP_OFFSET * chip);
}

static const char *link_name(uintptr_t base)
{
  return base == UCIE0_REG_BASE ? "ucie0" : "ucie1";
}

// This link's clocking off its PLLs, as ControllerTwoDieSpec's
// ctrl_clocking_pll sets it, with PLL8's lock found by software.
static int clocks_pll(uintptr_t base)
{
  uint64_t busy = 1;
  reg_write64(base + UCIE_CLK_GATE_EDGE_SEL, 1);
  set_global_delay(base, 25);
  set_main_clk_locked(base, 0, 2);
  set_rate_cfg(base, 0, 0, 2, 2);
  set_rate_cfg(base, 1, 0, 1, 2);
  set_rate_cfg(base, 2, 1, 1, 3);
  set_rate_cfg(base, 3, 0, 0, 2);
  set_rate_cfg(base, 4, 1, 0, 3);
  set_rate_cfg(base, 5, 2, 0, 2);
  set_freq_sel_auto(base, 1);
  for (int i = 0; i < 1024 && busy != 0; i++)
    busy = reg_read64(base + UCIE_CLK_CFG_BUSY);
  if (busy != 0) {
    printf("FAIL %s: the rate table's first apply never finished\n", link_name(base));
    return 1;
  }
  return 0;
}

static int link_up(uintptr_t base)
{
  return (reg_read64(base + UCIE_RAW_FORMAT_ENABLE) >> 47) & 1;
}

static int train(uintptr_t base)
{
  uint64_t t0 = rdcycle();
  // MBINIT runs at PLL8 / 4, and the /4 dividers power up in one of four
  // states. In one of them the first clock edge of each of MBINIT's bursts
  // misses the burst at the fixed phase above, and every retry fails. With the
  // clock running between bursts there is no first edge to miss.
  reg_write64(base + UCIE_RST, 0);
  reg_write64(base + UCIE_TX_CLK_DIRECT, 1);
  setup_ucie_digital_sw_trained(base, BRINGUP_RATE);
  for (int i = 0; i < LATE_WAITS && !link_up(base); i++)
    wait_link_training_sw(base, UCIE_LINK_UP_POLL_TRIES);
  uint64_t t1 = rdcycle();
  uint64_t status = reg_read64(base + UCIE_RAW_FORMAT_ENABLE);
  int up = link_up(base);
  printf("%s: %s after %lu cycles; LinkStatus %08lx, forwarded clock %d taps\n",
         link_name(base), up ? "up" : "NOT up", (unsigned long)(t1 - t0),
         (unsigned long)(status >> 32), __builtin_popcountll(reg_read64(base + UCIE_CLK_PHASE_SEL)));
  return up ? 0 : 1;
}

static int traffic(uint64_t me, uint64_t peer, int port)
{
  int bad = 0;
  volatile uint64_t *r_dram = remote(dram_inbox[port], peer);
  volatile uint64_t *r_spad = remote(SPAD_INBOX(port), peer);
  program_router(0, peer, port);
  uint64_t t0 = rdcycle();
  for (int i = 0; i < N_WORDS; i++) {
    r_dram[i] = pattern(me, port, i);
    r_spad[i] = ~pattern(me, port, i);
  }
  for (int i = 0; i < N_WORDS; i++) {
    if (r_dram[i] != pattern(me, port, i)) bad++;
    if (r_spad[i] != ~pattern(me, port, i)) bad++;
  }
  uint64_t t1 = rdcycle();
  asm volatile("fence" ::: "memory");
  *(volatile uint64_t *)remote(SPAD_FLAG(port), peer) = FLAG_MAGIC | me;
  printf("port %d: wrote and read back %d words in chip %lu's memory in %lu cycles, %d wrong\n",
         port, 2 * N_WORDS, (unsigned long)peer, (unsigned long)(t1 - t0), bad);

  int polls = 0;
  while (*SPAD_FLAG(port) != (FLAG_MAGIC | peer) && polls < WAIT_POLLS) polls++;
  if (polls == WAIT_POLLS) {
    printf("FAIL port %d: chip %lu's flag never arrived\n", port, (unsigned long)peer);
    return bad + 1;
  }
  asm volatile("fence" ::: "memory");
  int lbad = 0;
  for (int i = 0; i < N_WORDS; i++) {
    if (dram_inbox[port][i] != pattern(peer, port, i)) lbad++;
    if (SPAD_INBOX(port)[i] != ~pattern(peer, port, i)) lbad++;
  }
  printf("port %d: chip %lu's %d words in this chip's memory, %d wrong\n",
         port, (unsigned long)peer, 2 * N_WORDS, lbad);
  return bad + lbad;
}

void __main(void)
{
  if (read_csr(mhartid) != ROCKET_HART)
    for (;;) asm volatile("wfi");

  uint64_t me = reg_read64(CHIP_ID_ADDR);
  if (me != 1 && me != 2) {
    printf("FAIL: chip ID %lu, expected 1 or 2\n", (unsigned long)me);
    exit(1);
  }
  uint64_t peer = 3 - me;
  printf("chip %lu: UCIe bring-up on hart %lu (marchid %lu)\n", (unsigned long)me,
         (unsigned long)read_csr(mhartid), (unsigned long)read_csr(marchid));

  // Clear this chip's flags before the partner can set them.
  for (int port = 0; port < 2; port++) *SPAD_FLAG(port) = 0;

  int fails = 0;
  uint64_t t0 = rdcycle();
  fails += clocks_pll(UCIE0_REG_BASE);
  fails += clocks_pll(UCIE1_REG_BASE);
  set_ungate_src(UCIE0_REG_BASE, UCIE_CLK_UNGATE_SRC_MMIO, 0);
  set_ungate_src(UCIE1_REG_BASE, UCIE_CLK_UNGATE_SRC_MMIO, 0);
  printf("clocks: both links on PLL8 / 4, rate table set, in %lu cycles\n",
         (unsigned long)(rdcycle() - t0));
  if (fails) exit(1);

  // Chip 1's ucie1 meets chip 2's ucie0 first.
  uintptr_t first = me == 1 ? UCIE1_REG_BASE : UCIE0_REG_BASE;
  uintptr_t second = me == 1 ? UCIE0_REG_BASE : UCIE1_REG_BASE;
  fails += train(first);
  fails += train(second);
  if (fails) exit(1);

  for (int port = 0; port < 2; port++) fails += traffic(me, peer, port);
  if (fails) {
    printf("FAIL: chip %lu, %d errors\n", (unsigned long)me, fails);
    exit(1);
  }
  printf("chip %lu: both links up, traffic clean through both ports\n", (unsigned long)me);
  exit(0);
}

int main(void)
{
  __main();
  return 0;
}
