// Checks every interrupt of both UCIe links.
//
// The two links are wired to each other. Hart 2 brings up link 0, takes the
// interrupts and prints the results. Hart 0 brings up link 1. Hart 1 is idle.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "ucie.h"
#include "ucie_irq.h"

#define IRQ_HART 2
#define HELPER_HART 0

#define UART_TXDATA 0x10020000UL
#define UART_TXCTRL 0x10020008UL
#define UART_DIV 0x10020018UL

// Clock settings of the simulation, as in ucie-digital-loopback.c
#define CLK_EDGE_SEL 1
#define CLK_DELAY_TAPS 34

// Register and bits used by the checks
#define LINK_CONTROL UCIE_RAW_FORMAT_ENABLE
#define LINK_RETRAIN (1u << 11)
#define LINK_TRAINING (1u << 16)
#define TRAIN_BY_SW 1u

#define KIND_MASK(kind) (1u << (kind))
#define PENDING_MASK(link, kind) (1u << UCIE_IRQ_ID(link, kind))

static int failed_checks;

// Prints the result of a check and counts the failures
static void check(int passed, const char *description)
{
	printf("%s %s\n", passed ? "ok  " : "FAIL", description);
	if (!passed)
		failed_checks++;
}

// Same as check, and prints the link number
static void check_link(int passed, unsigned int link, const char *description)
{
	char message[64];

	snprintf(message, sizeof(message), "link %u: %s", link, description);
	check(passed, message);
}

// Waits for a number of clock cycles
static void wait_cycles(unsigned long cycles)
{
	unsigned long start_cycle = rdcycle();

	while (rdcycle() - start_cycle < cycles)
		;
}

// Waits until a count is higher than `previous`. Returns 0 on a timeout.
static int wait_for_count(volatile uint32_t *count, uint32_t previous)
{
	for (int attempt = 0; attempt < 200000; attempt++) {
		if (*count > previous)
			return 1;
	}
	return 0;
}

// Waits for the first interrupt of a kind. Returns 0 on a timeout.
static int wait_for_interrupt(unsigned int link, unsigned int kind)
{
	return wait_for_count(&ucie_irq_log[link].interrupt_count[kind], 0);
}

// Waits until a bit of a register is set. Returns 0 on a timeout.
static int wait_for_bit(uintptr_t address, uint32_t bit_mask)
{
	for (int attempt = 0; attempt < 20000; attempt++) {
		if (reg_read32(address) & bit_mask)
			return 1;
	}
	return 0;
}

// Returns the pending interrupts of the PLIC
static uint32_t pending_interrupts(void)
{
	return reg_read32(PLIC_PENDING);
}

// Checks that no interrupt is pending
static void check_idle(const char *description)
{
	wait_cycles(500);
	check(pending_interrupts() == 0 && !(read_csr(mip) & MIP_MEIP),
	      description);
}

// BRING-UP

enum { BRING_UP_NONE, BRING_UP_BY_HW, BRING_UP_BY_SW };

static volatile uint32_t helper_request;

// Brings up one link, trained by hardware or by software
static void bring_up(unsigned int link, uint32_t trained_by)
{
	uintptr_t base = ucie_irq_base[link];
	uint32_t train_mode;

	reg_write64(base + UCIE_RST, 0);
	reg_write64(base + UCIE_TX_CLK_DIRECT, 1);
	reg_write64(base + UCIE_CLK_GATE_EDGE_SEL, CLK_EDGE_SEL);
	set_global_delay(base, CLK_DELAY_TAPS);
	if (trained_by == BRING_UP_BY_SW) {
		setup_ucie_digital_sw_trained(base, 0);
		return;
	}
	train_mode = reg_read32(base + UCIE_IRQ_TRAIN_MODE);
	reg_write32(base + UCIE_IRQ_TRAIN_MODE, train_mode & ~TRAIN_BY_SW);
	setup_ucie_digital(base);
}

// Brings up link 1 on hart 0, when hart 2 requests it
static void run_helper(void)
{
	for (;;) {
		uint32_t trained_by = helper_request;

		if (trained_by == BRING_UP_NONE)
			continue;
		bring_up(1, trained_by);
		asm volatile("fence" ::: "memory");
		helper_request = BRING_UP_NONE;
	}
}

// Waits until a link is up. Returns 0 on a timeout.
static int wait_for_link_up(unsigned int link)
{
	for (int attempt = 0; attempt < 20000; attempt++) {
		uint32_t link_status =
			reg_read32(ucie_irq_base[link] + UCIE_IRQ_LINK_STATUS);

		if ((link_status & (UCIE_LINK_UP | LINK_TRAINING)) ==
		    UCIE_LINK_UP)
			return 1;
	}
	return 0;
}

// Brings up both links. Ends the program if one fails.
static void bring_up_both(uint32_t trained_by)
{
	helper_request = trained_by;
	bring_up(0, trained_by);
	while (helper_request != BRING_UP_NONE)
		;
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++) {
		if (wait_for_link_up(link))
			continue;
		printf("FAIL link %u never came up\n", link);
		exit(1);
	}
}

// Causes a framing error on both links, once they are up. The write to the
// UART makes the simulation invert the Valid Lane for one UI.
static void cause_framing_errors(void)
{
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++)
		wait_for_link_up(link);
	wait_cycles(1000);
	reg_write32(UART_TXDATA, 0xff);
}

// CHECKS

// Checks the training interrupt. No results are left for the handler, as the
// training software reads them first.
static void check_training(void)
{
	uint32_t expected_pending = 0;

	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++) {
		ucie_irq_mask(link, 0);
		reg_write64(ucie_irq_base[link] + UCIE_RST, 0);
		ucie_irq_enable(link, KIND_MASK(UCIE_IRQ_TRAINING));
		expected_pending |= PENDING_MASK(link, UCIE_IRQ_TRAINING);
	}
	bring_up_both(BRING_UP_BY_SW);
	check(pending_interrupts() == expected_pending,
	      "both training interrupts, and no other");
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++) {
		volatile struct ucie_irq_log *link_log = &ucie_irq_log[link];

		ucie_irq_mask(link, 1);
		check_link(wait_for_interrupt(link, UCIE_IRQ_TRAINING) &&
				   link_log->empty_count == 1,
			   link, "training");
		ucie_irq_enable(link, 0);
	}
	check_idle("idle after the training interrupts");
}

// Checks the link event interrupt, raised by the links coming up
static void check_link_events(void)
{
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++) {
		volatile struct ucie_irq_log *link_log = &ucie_irq_log[link];

		ucie_irq_enable(link, KIND_MASK(UCIE_IRQ_LINK_EVENT) |
					      KIND_MASK(UCIE_IRQ_LINK_ERROR));
		check_link(wait_for_interrupt(link, UCIE_IRQ_LINK_EVENT) &&
				   link_log->link_is_up && link_log->events,
			   link, "link event");
	}
	check_idle("idle after the link events");
}

// Checks the link error interrupt, raised by a retrain
static void check_link_errors(void)
{
	uintptr_t link_control = ucie_irq_base[0] + LINK_CONTROL;

	reg_write32(link_control, reg_read32(link_control) | LINK_RETRAIN);
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++) {
		volatile struct ucie_irq_log *link_log = &ucie_irq_log[link];

		check_link(wait_for_interrupt(link, UCIE_IRQ_LINK_ERROR) &&
				   link_log->errors &&
				   link_log->correctable_errors,
			   link, "link error");
	}
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++)
		wait_for_link_up(link);
	check_idle("idle after the link errors");
}

// Checks the framing error interrupt, with and without its mask
static void check_framing_errors(void)
{
	volatile uint32_t *link1_count =
		&ucie_irq_log[1].interrupt_count[UCIE_IRQ_PL_ERROR];

	ucie_irq_enable(0, KIND_MASK(UCIE_IRQ_PL_ERROR));
	ucie_irq_enable(1, 0);
	cause_framing_errors();
	check_link(wait_for_interrupt(0, UCIE_IRQ_PL_ERROR), 0, "pl_error");
	check_link(wait_for_bit(ucie_irq_base[1] + UCIE_PL_ERROR_RECEIVED, 1) &&
			   *link1_count == 0,
		   1, "no interrupt for a masked pl_error");
	check_idle("idle after the pl_error");
	ucie_irq_enable(1, KIND_MASK(UCIE_IRQ_PL_ERROR));
	check_link(wait_for_interrupt(1, UCIE_IRQ_PL_ERROR), 1, "pl_error");
	ucie_irq_enable(1, 0);
	check_idle("idle after both");
}

// Checks that a second error isn't lost while the first is handled
static void check_second_error(void)
{
	volatile uint32_t *error_count =
		&ucie_irq_log[0].interrupt_count[UCIE_IRQ_PL_ERROR];
	unsigned int plic_context = PLIC_M_CONTEXT(read_csr(mhartid));
	uint32_t previous_count = *error_count;
	uint32_t interrupt_id;

	clear_csr(mstatus, MSTATUS_MIE);
	cause_framing_errors();
	check(wait_for_bit(PLIC_PENDING, PENDING_MASK(0, UCIE_IRQ_PL_ERROR)),
	      "a pl_error waits for the hart");
	interrupt_id = reg_read32(PLIC_CLAIM(plic_context));
	check(interrupt_id == UCIE_IRQ_ID(0, UCIE_IRQ_PL_ERROR),
	      "claimed by hand");
	ucie_irq_handle(0, UCIE_IRQ_PL_ERROR);
	cause_framing_errors();
	check(wait_for_bit(ucie_irq_base[0] + UCIE_PL_ERROR_RECEIVED, 1) &&
		      reg_read32(PLIC_CLAIM(plic_context)) == 0,
	      "the second one waits for the first");
	reg_write32(PLIC_CLAIM(plic_context), interrupt_id);
	set_csr(mstatus, MSTATUS_MIE);
	check(wait_for_count(error_count, previous_count + 1),
	      "the second one isn't lost");
	check_idle("idle after the second one");
}

// Runs all checks on hart 2 and ends the program
static void run_checks(void)
{
	reg_write32(UART_DIV, 15);
	reg_write32(UART_TXCTRL, 1);

	ucie_irq_init();
	for (unsigned int link = 0; link < UCIE_IRQ_LINKS; link++)
		ucie_irq_mask(link, 1);
	check_idle("no interrupt from links in reset");

	check_training();
	bring_up_both(BRING_UP_BY_HW);
	check_idle("no interrupt without an enable");
	check_link_events();
	check_link_errors();
	check_framing_errors();
	check_second_error();

	printf("UCIe interrupts %s\n", failed_checks ? "FAILED" : "passed");
	exit(failed_checks != 0);
}

void __main(void)
{
	unsigned long hart = read_csr(mhartid);

	if (hart == IRQ_HART)
		run_checks();
	if (hart == HELPER_HART)
		run_helper();
	for (;;)
		asm volatile("wfi");
}

int main(void)
{
	__main();
	return 0;
}
