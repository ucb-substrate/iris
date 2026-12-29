// Single-chip loopback harness (each link looped onto itself), chip ID 1.
//
// A request whose chip ID matches no router-table entry must get one error
// response and must not leave the chip. Rocket's and Shuttle's caches do not
// trap on a denied uncached response (Rocket reports it on errors.bus, which
// Iris leaves unconnected), so the load just returns 0; the observable is link
// 0's UCIE_LAST_SEEN_TL_REQ (the last address on its manager port), which
// must still hold the last routed address.
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "mmio.h"
#include "router.h"
#include "ucie.h"

#ifndef CENTRED_DELAY_TAPS
#define CENTRED_DELAY_TAPS 34ULL
#endif
#ifndef CENTRED_EDGE_SEL
#define CENTRED_EDGE_SEL 1ULL
#endif
#define UCIE0_REG_BASE 0x200000UL
#define OFFCHIP_OFFSET 0x800000000UL

static uint64_t buf[8] __attribute__((aligned(64)));

static int remote_rw(uint64_t chip) {
  volatile uint64_t *r = (volatile uint64_t *)((uintptr_t)buf + OFFCHIP_OFFSET * chip);
  for (int i = 0; i < 8; i++) r[i] = 0x1234000000000000ULL + i;
  for (int i = 0; i < 8; i++) if (r[i] != 0x1234000000000000ULL + i) return 1;
  return 0;
}

int main(void) {
  if (reg_read64(CHIP_ID_ADDR) != 1) { printf("FAIL: chip ID must be 1\n"); return 1; }
  reg_write64(UCIE0_REG_BASE + UCIE_CLK_GATE_EDGE_SEL, CENTRED_EDGE_SEL);
  set_global_delay(UCIE0_REG_BASE, CENTRED_DELAY_TAPS);
  setup_ucie_digital(UCIE0_REG_BASE);

  program_router(0, 1, 0); // this chip, out port 0 and back through the loopback
  if (remote_rw(1)) { printf("FAIL: routed access before the miss\n"); return 1; }
  uint64_t seen = reg_read64(UCIE0_REG_BASE + UCIE_LAST_SEEN_TL_REQ);

  // Chip 3 has no entry: a table miss. One error response, data 0.
  volatile uint64_t *miss = (volatile uint64_t *)((uintptr_t)buf + OFFCHIP_OFFSET * 3);
  uint64_t v = *miss;
  for (volatile int i = 0; i < 20000; i++) ; // time for a stray copy to come round
  uint64_t seen_after = reg_read64(UCIE0_REG_BASE + UCIE_LAST_SEEN_TL_REQ);
  if (v != 0 || seen_after != seen) {
    printf("FAIL: miss read %lx; link 0 last saw %lx, was %lx (the miss left the chip)\n",
           (unsigned long)v, (unsigned long)seen_after, (unsigned long)seen);
    return 1;
  }
  if (remote_rw(1)) { printf("FAIL: routed access after the miss\n"); return 1; }
  printf("router-miss: all checks passed\n");
  return 0;
}
