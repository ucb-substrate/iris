// Interrupt handler and setup for both UCIe links.
//
// Call ucie_irq_mask before the sideband clock of a link stops. Its registers
// can't be read without that clock.

#ifndef __UCIE_IRQ_H__
#define __UCIE_IRQ_H__

#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "mmio.h"
#include "ucie.h"

// INTERRUPT NUMBERS

// PLIC source 1 is the UART
#define UCIE_IRQ_FIRST 2
#define UCIE_IRQ_LINKS 2
enum {
	UCIE_IRQ_LINK_EVENT = 0,
	UCIE_IRQ_LINK_ERROR = 1,
	UCIE_IRQ_TRAINING = 2,
	UCIE_IRQ_PL_ERROR = 3,
	UCIE_IRQ_KINDS = 4
};

#define UCIE_IRQ_ID(link, kind) \
	(UCIE_IRQ_FIRST + (link) * UCIE_IRQ_KINDS + (kind))

static const uintptr_t ucie_irq_base[UCIE_IRQ_LINKS] = { 0x200000UL,
							 0x220000UL };

// PLIC

#define PLIC_BASE 0xc000000UL
#define PLIC_PRIORITY(id) (PLIC_BASE + 4UL * (id))
#define PLIC_PENDING (PLIC_BASE + 0x1000UL)
#define PLIC_ENABLE(plic_context) \
	(PLIC_BASE + 0x2000UL + 0x80UL * (plic_context))
#define PLIC_THRESHOLD(plic_context) \
	(PLIC_BASE + 0x200000UL + 0x1000UL * (plic_context))
#define PLIC_CLAIM(plic_context) (PLIC_THRESHOLD(plic_context) + 4UL)

// Machine mode context of a hart
#define PLIC_M_CONTEXT(hart) (2UL * (hart))

// LINK REGISTERS

#define UCIE_IRQ_LINK_STATUS UCIE_RAW_FORMAT_ENABLED
#define UCIE_IRQ_LINK_NOTIFY UCIE_LINK_STATUS_CHANGED_INT_EN
#define UCIE_IRQ_TRAIN_MODE UCIE_TRAIN_SW_JOBS_EN
#define UCIE_IRQ_TRAIN_CTRL UCIE_TRAIN_CTRL_FINISH
#define UCIE_IRQ_TRAIN_STS UCIE_TRAIN_STS_JOB_BUSY
#define UCIE_IRQ_RESULT_LO UCIE_TRAIN_RESULT_PASS_VEC
#define UCIE_IRQ_RESULT_HI (UCIE_TRAIN_RESULT_PASS_VEC + 4)

// Link Status bits for link up, the events and the errors
#define UCIE_LINK_UP (1u << 15)
#define UCIE_LINK_EVENTS (3u << 17)
#define UCIE_LINK_ERRORS (7u << 19)

// Enables of the events and the errors
#define UCIE_LINK_EVENT_EN 0x3u
#define UCIE_LINK_ERROR_EN ((1u << 17) | (1u << 19) | (1u << 21))

#define UCIE_TRAIN_IRQ_EN (1u << 2)
#define UCIE_TRAIN_POP (1u << 2)
#define UCIE_TRAIN_LEVEL(status) (((status) >> 6) & 0xfu)
#define UCIE_TRAIN_SW_ACTIVE (1u << 15)

// Interrupt counts and status of one link
struct ucie_irq_log {
	uint32_t interrupt_count[UCIE_IRQ_KINDS];
	uint32_t empty_count; // interrupts without a status bit set
	uint32_t events; // Link Status bits 17 and 18
	uint32_t errors; // Link Status bits 19 to 21
	uint32_t link_is_up; // 1 if the link was up after the last event
	uint32_t uncorrectable_errors; // Uncorrectable Error Status
	uint32_t correctable_errors; // Correctable Error Status
	uint32_t result_count; // number of training results read
	uint32_t last_result_low; // lower half of the last training result
	uint32_t last_result_high; // upper half of the last training result
};

static volatile struct ucie_irq_log ucie_irq_log[UCIE_IRQ_LINKS];

// HANDLER

// Reads status bits and clears the ones that are set
static inline uint32_t ucie_irq_read_and_clear(uintptr_t address, uint32_t mask)
{
	uint32_t set_bits = reg_read32(address) & mask;

	reg_write32(address, set_bits);
	return set_bits;
}

// Handles one interrupt of a link and updates its log
static inline void ucie_irq_handle(unsigned int link, unsigned int kind)
{
	uintptr_t base = ucie_irq_base[link];
	volatile struct ucie_irq_log *link_log = &ucie_irq_log[link];
	uint32_t handled = 0;

	switch (kind) {
	case UCIE_IRQ_LINK_EVENT:
		handled = ucie_irq_read_and_clear(base + UCIE_IRQ_LINK_STATUS,
						  UCIE_LINK_EVENTS);
		link_log->events |= handled;

		// Read after clearing the event, so that no change is missed
		link_log->link_is_up =
			(reg_read32(base + UCIE_IRQ_LINK_STATUS) &
			 UCIE_LINK_UP) != 0;
		break;

	case UCIE_IRQ_LINK_ERROR:
		// Clear first, so that a new error raises the interrupt again
		handled = ucie_irq_read_and_clear(base + UCIE_IRQ_LINK_STATUS,
						  UCIE_LINK_ERRORS);
		link_log->errors |= handled;
		link_log->uncorrectable_errors |= ucie_irq_read_and_clear(
			base + UCIE_UNCORR_ERR_STATUS, ~0u);
		link_log->correctable_errors |= ucie_irq_read_and_clear(
			base + UCIE_CORR_ERR_STATUS, ~0u);
		break;

	case UCIE_IRQ_TRAINING: {
		uint32_t status = reg_read32(base + UCIE_IRQ_TRAIN_STS);

		// Results can only be read during software training.
		// Otherwise turn the interrupt off.
		if (!(status & UCIE_TRAIN_SW_ACTIVE)) {
			uint32_t mode = reg_read32(base + UCIE_IRQ_TRAIN_MODE);

			reg_write32(base + UCIE_IRQ_TRAIN_MODE,
				    mode & ~UCIE_TRAIN_IRQ_EN);
			break;
		}
		while (UCIE_TRAIN_LEVEL(status) != 0) {
			link_log->last_result_low =
				reg_read32(base + UCIE_IRQ_RESULT_LO);
			link_log->last_result_high =
				reg_read32(base + UCIE_IRQ_RESULT_HI);
			reg_write32(base + UCIE_IRQ_TRAIN_CTRL, UCIE_TRAIN_POP);
			link_log->result_count++;
			handled++;
			status = reg_read32(base + UCIE_IRQ_TRAIN_STS);
		}
		break;
	}

	case UCIE_IRQ_PL_ERROR:
		handled = ucie_irq_read_and_clear(base + UCIE_PL_ERROR_RECEIVED,
						  1u);
		break;
	}

	link_log->interrupt_count[kind]++;
	if (handled == 0)
		link_log->empty_count++;
}

// Handles all pending interrupts
static inline void ucie_irq_handle_all(unsigned int plic_context)
{
	uint32_t interrupt_id;

	while ((interrupt_id = reg_read32(PLIC_CLAIM(plic_context))) != 0) {
		unsigned int index = interrupt_id - UCIE_IRQ_FIRST;

		if (interrupt_id >= UCIE_IRQ_FIRST &&
		    index < UCIE_IRQ_LINKS * UCIE_IRQ_KINDS)
			ucie_irq_handle(index / UCIE_IRQ_KINDS,
					index % UCIE_IRQ_KINDS);

		// Clear the status before completing the interrupt
		asm volatile("fence" ::: "memory");
		reg_write32(PLIC_CLAIM(plic_context), interrupt_id);
	}
}

// Handles external interrupts. Any other trap ends the program.
uintptr_t handle_trap(uintptr_t epc, uintptr_t cause, uintptr_t tval,
		      uintptr_t regs[32])
{
	(void)tval;
	(void)regs;
	if (cause == ((1UL << 63) | IRQ_M_EXT)) {
		ucie_irq_handle_all(PLIC_M_CONTEXT(read_csr(mhartid)));
		return epc;
	}
	_Exit(cause & 0xff);
}

// SETUP

// Turns the interrupts of a link on or off for this hart
static inline void ucie_irq_mask(unsigned int link, int turn_on)
{
	unsigned int plic_context = PLIC_M_CONTEXT(read_csr(mhartid));
	uint32_t link_bits = ((1u << UCIE_IRQ_KINDS) - 1)
			     << UCIE_IRQ_ID(link, 0);
	uint32_t enable_bits = reg_read32(PLIC_ENABLE(plic_context));

	reg_write32(PLIC_ENABLE(plic_context),
		    turn_on ? enable_bits | link_bits :
			      enable_bits & ~link_bits);
	asm volatile("fence" ::: "memory");
}

// Initializes the PLIC and turns on interrupts for this hart
static inline void ucie_irq_init(void)
{
	unsigned int plic_context = PLIC_M_CONTEXT(read_csr(mhartid));

	for (unsigned int id = 1; id < UCIE_IRQ_ID(UCIE_IRQ_LINKS, 0); id++)
		reg_write32(PLIC_PRIORITY(id), 1);
	reg_write32(PLIC_ENABLE(plic_context), 0);
	reg_write32(PLIC_THRESHOLD(plic_context), 0);
	asm volatile("fence" ::: "memory");
	set_csr(mie, MIP_MEIP);
	set_csr(mstatus, MSTATUS_MIE);
}

// Selects which interrupts a link raises, one bit for each kind. Leave
// UCIE_IRQ_TRAINING off in a program that reads the training results itself.
static inline void ucie_irq_enable(unsigned int link, uint32_t kinds)
{
	uintptr_t base = ucie_irq_base[link];
	int event = (kinds >> UCIE_IRQ_LINK_EVENT) & 1;
	int error = (kinds >> UCIE_IRQ_LINK_ERROR) & 1;
	int training = (kinds >> UCIE_IRQ_TRAINING) & 1;
	int pl_error = (kinds >> UCIE_IRQ_PL_ERROR) & 1;
	uint32_t mode = reg_read32(base + UCIE_IRQ_TRAIN_MODE);

	reg_write32(base + UCIE_IRQ_LINK_NOTIFY,
		    (event ? UCIE_LINK_EVENT_EN : 0) |
			    (error ? UCIE_LINK_ERROR_EN : 0));
	reg_write32(base + UCIE_IRQ_TRAIN_MODE,
		    training ? mode | UCIE_TRAIN_IRQ_EN :
			       mode & ~UCIE_TRAIN_IRQ_EN);

	// This register is a mask, so 0 turns the interrupt on
	reg_write32(base + UCIE_PL_ERROR_RECEIVED_MASK, !pl_error);
	asm volatile("fence" ::: "memory");
}

#endif
