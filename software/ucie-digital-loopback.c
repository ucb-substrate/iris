#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "marchid.h"
#include "mmio.h"
#include "router.h"
#include "ucie.h"

// The forwarded clock's global delay and TX gate edge select, centred on the
// data: the code training found on silicon; on the simulation harness, 34 taps
// with edge select 1 (the UCIe repo's `Codegen.digitalGlobalDelayTaps` and
// `digitalClkGateEdgeSel`, as `PT_CENTRED_*` in phytest.h), so that the
// controller's gated clock samples a frame's first UI with its first edge
// (ucie/docs/phytest_bringup.md, step 5).
#ifndef CENTRED_DELAY_TAPS
#define CENTRED_DELAY_TAPS 34ULL
#endif
#ifndef CENTRED_EDGE_SEL
#define CENTRED_EDGE_SEL 1ULL
#endif

#define UCIE0_REG_BASE 0x200000UL
#define UCIE1_REG_BASE 0x220000UL
#define ROUTER_MMIO 0x4000
#define CHIP_ID_ADDR 0x4080
#define OFFCHIP_OFFSET 0x800000000L

uint32_t src[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
uint32_t dest[10];
uint32_t test[10];

int rw_mem(uint64_t offset) {
  // remote = dest on the other chip: same local address as our dest, tagged with target chip ID.
  // offset = OFFCHIP_OFFSET * target_chipId (a byte offset, added via uint8_t* cast).
  void *remote = (void *)((uint8_t *)dest + offset);

  size_t write_start = rdcycle();
  memcpy(remote, src, sizeof(src));
  size_t write_end = rdcycle();

  printf("Wrote %ld bytes in %ld cycles\n", sizeof(src), write_end - write_start);

  size_t read_start = rdcycle();
  memcpy(test, remote, sizeof(src));
  size_t read_end = rdcycle();

  for (int i = 0; i < 10; i++) {
      if (src[i] != test[i]) {
        printf("Remote write/read failed at index %d: wrote %x, read %x\n", i, src[i], test[i]);
        exit(1);
      }
  }

  printf("Read %ld bytes in %ld cycles\n", sizeof(src), read_end - read_start);

  return 0;
}

int main(void) {

  int chip_id = reg_read64(CHIP_ID_ADDR);

  printf("Got chip ID: %d\n", chip_id);

  printf("Setting up UCIe0 (digital controller)\n");
  reg_write64(UCIE0_REG_BASE + UCIE_CLK_GATE_EDGE_SEL, CENTRED_EDGE_SEL);
  set_global_delay(UCIE0_REG_BASE, CENTRED_DELAY_TAPS);
  setup_ucie_digital(UCIE0_REG_BASE);
  printf("UCIe0 RX lanes held back %ld UI to align words\n",
         reg_read64(UCIE0_REG_BASE + UCIE_RX_UI_DELAY));
  printf("Setting up UCIe1 (digital controller)\n");
  reg_write64(UCIE1_REG_BASE + UCIE_CLK_GATE_EDGE_SEL, CENTRED_EDGE_SEL);
  set_global_delay(UCIE1_REG_BASE, CENTRED_DELAY_TAPS);
  setup_ucie_digital(UCIE1_REG_BASE);
  printf("UCIe1 RX lanes held back %ld UI to align words\n",
         reg_read64(UCIE1_REG_BASE + UCIE_RX_UI_DELAY));

  printf("Testing UCIe at port 0\n");
  program_router(0, 1, 0);
  rw_mem(OFFCHIP_OFFSET);

  printf("Testing UCIe at port 1\n");
  program_router(0, 1, 1);
  rw_mem(OFFCHIP_OFFSET);

  printf("UCIe digital loopback test complete\n");

  return 0;
}
