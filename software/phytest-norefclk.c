// PhyTest on UCIe0, looped back, with no PLL reference clock (`refClk`
// undriven) and the bypass clocks present.
//
// Software moves the main clock onto PLL8 the way `set_main_clk_locked` does,
// with one round of `pll_lock_ungate`, which must refuse the PLL: with no
// reference its loop never clocks, so its code never moves. Then the way back
// (guide section 3, rule 3): release the gate, put the main clock back on its
// bypass pin, turn PLL8 off, and run PhyTest on the bypass clocks.
//
// `set_main_clk_locked` itself runs 16 such rounds before it gives up, which
// on Iris is about 9 ms; one round shows the same refusal.

#include "phytest.h"

#define N_PACKETS 64
#define MAIN_PLL8 0
#define MAIN_BYPASS 3
#define TX_DIV4 2

int main(void) {
  const uintptr_t base = UCIE0_REG_BASE;

  pt_begin("ucie0", "main clock onto PLL8 with no reference clock");
  pt_check_meter(base, UCIE_CLK_METER_PHY_TEST, PT_PHY_TEST_BYPASS_MHZ,
                 "PHY test on its bypass pin");
  reg_write64(base + UCIE_PLL8_EN, 1);
  reg_write64(base + UCIE_MAIN_CLK_SEL, MAIN_PLL8);
  reg_write64(base + UCIE_TX_CLK_DIV, TX_DIV4);
  uint64_t src0 = pt_rd(base, UCIE_CLK_CFG_UNGATE_SRC);
  uint64_t delay0 = pt_rd(base, UCIE_CLK_CFG_UNGATE_DELAY);
  set_ungate_src(base, UCIE_CLK_UNGATE_SRC_MMIO, delay0);
  reg_write64(base + UCIE_CLK_CFG_APPLY, 1);
  pll_lock_ungate(base);
  uint64_t busy = pt_rd(base, UCIE_CLK_CFG_BUSY);
  printf("[ucie0] after pll_lock_ungate: apply busy %lu, PLL8 code %lu\n", busy,
         pt_rd(base, UCIE_PLL8_CODE_INT));
  PT_CHECK(busy == 1, "the apply finished: software let an unreferenced PLL through");

  // The way back.
  release_clk_gate(base);
  pt_wait_clk_cfg(base);
  set_ungate_src(base, src0, delay0);
  reg_write64(base + UCIE_MAIN_CLK_SEL, MAIN_BYPASS);
  apply_clk_cfg(base);
  PT_CHECK(pt_wait_clk_cfg(base), "the apply back onto the bypass clock never finished");
  reg_write64(base + UCIE_PLL8_EN, 0);

  pt_begin("ucie0", "PhyTest on the bypass clocks, /4");
  pt_setup(base);
  pt_check_meter(base, UCIE_CLK_METER_TX_DIV, PT_BYPASS_MHZ / 64, "TX divided");
  pt_lfsr_check(base, N_PACKETS, "bypass /4 after the refused PLL");

  pt_finish("phytest-norefclk");
  return 0;
}
