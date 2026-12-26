#include "arch.h"
#include "board.h"
#include "kernel.h"

void arch_timer_start(void)
{
	uint64_t freq;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	__asm__ volatile("msr cntv_tval_el0, %0; msr cntv_ctl_el0, %1; isb"
			 :: "r"(freq / 100), "r"(1ul) : "memory");
}

void arch_timer_stop(void)
{
	__asm__ volatile("msr cntv_ctl_el0, xzr; isb" ::: "memory");
}

void arch_halt(void)
{
	for (;;)
		__asm__ volatile("wfe");
}

void fatal_exception(uint64_t syndrome, uint64_t pc, uint64_t addr)
{
	print("Exception ESR=");
	print_hex(syndrome);
	print(" PC=");
	print_hex(pc);
	print(" FAR=");
	print_hex(addr);
	panic("unexpected exception");
}

struct frame *dispatch(struct frame *frame, bool irq)
{
	if (irq) {
		uint32_t token = interrupt_ack();
		if ((token & 1023) == 1023)
			return frame;
		if (!is_timer_irq(token))
			panic("unexpected IRQ");
		arch_timer_start();
		interrupt_finish(token);
		return on_tick(frame);
	}
	uint64_t esr, addr;
	__asm__ volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(addr));
	switch (esr >> 26) {
	case 0x15: /* SVC64 */
		return on_syscall(frame, frame->x[8], frame->x[0]);
	case 0x24: { /* Data abort from EL0 */
		enum user_fault reason = FAULT_OTHER;
		/* The probes are reads with a valid fault address and no table walk. */
		if (!(esr & ((1u << 10) | (1u << 7) | (1u << 6)))) {
			unsigned status = esr & 0x3c; /* Ignore the translation level. */
			if (status == 0x0c)
				reason = FAULT_PERMISSION;
			else if (status == 0x04)
				reason = FAULT_TRANSLATION;
		}
		return on_fault(addr, reason);
	}
	default:
		fatal_exception(esr, frame->pc, addr);
		__builtin_unreachable();
	}
}
