#include "arch.h"
#include "layout.h"

/* The virt board loads us in the first 2 MiB of RAM. Only map the image,
 * one user stack per address space and the low device window. */
#define RAM BOARD_RAM_BASE
#define STACK_TOP (RAM + 0x200000)
#define PAGE 4096
#define TABLE 3ul
#define AF (1ul << 10)
#define NON_GLOBAL (1ul << 11)
#define INNER (3ul << 8)
#define RO (1ul << 7)
#define USER (1ul << 6)
#define PXN (1ul << 53)
#define UXN (1ul << 54)

extern char __text[], __user[], __rodata[], __data[], __stack_top[];
struct tables {
	uint64_t l1[512], l2[512], l3[512];
};
static _Alignas(PAGE) struct tables spaces[TASK_COUNT];
static _Alignas(PAGE) uint64_t stacks[TASK_COUNT][PAGE / 8];

void arch_reset_stack(unsigned task)
{
	for (unsigned i = 0; i < PAGE / 8; ++i)
		stacks[task][i] = 0;
}

void arch_select(unsigned task)
{
	/* No ASID reuse protocol yet: invalidate all translations on this CPU. */
	__asm__ volatile("dsb ishst; msr ttbr0_el1, %0; isb; tlbi vmalle1; dsb ish; isb"
			 :: "r"(&spaces[task]) : "memory");
}

void arch_init(void)
{
	for (unsigned i = 0; i < TASK_COUNT; ++i) {
		struct tables *t = &spaces[i];
		t->l1[BOARD_DEVICE_BASE >> 30] = BOARD_DEVICE_BASE | 1 | (1 << 2) | AF | PXN | UXN;
		t->l1[RAM >> 30] = (uintptr_t)t->l2 | TABLE;
		t->l2[0] = (uintptr_t)t->l3 | TABLE;
		for (uintptr_t p = (uintptr_t)__text; p < (uintptr_t)__stack_top; p += PAGE) {
			uint64_t flags = PXN | UXN;
			if (p < (uintptr_t)__user)
				flags = RO | UXN;
			else if (p < (uintptr_t)__rodata)
				flags = USER | RO | PXN;
			else if (p < (uintptr_t)__data)
				flags |= RO;
			t->l3[(p - RAM) / PAGE] = p | flags | AF | INNER | TABLE;
		}
		t->l3[511] = (uintptr_t)stacks[i] | NON_GLOBAL | USER | PXN | UXN | AF | INNER | TABLE;
	}
	/* 39-bit VA, 4K pages, inner shareable WBWA, TTBR1 disabled, 32-bit PA. */
	uint64_t tcr = 25 | (1 << 8) | (1 << 10) | (3 << 12) | (1 << 23);
	__asm__ volatile("msr mair_el1, %0; msr tcr_el1, %1; isb"
			 :: "r"(0xfful), "r"(tcr) : "memory");
	arch_select(0);
	uint64_t sctlr;
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	sctlr |= (1ul << 12) | (1ul << 2) | 1;
	__asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(sctlr) : "memory");
}

void arch_prepare(struct frame *frame, void (*entry)(uint64_t), uint64_t arg)
{
	*frame = (struct frame){ .x = { arg }, .pc = (uintptr_t)entry, .sp = STACK_TOP,
				 .status = 0x340 }; /* EL0t, IRQ enabled */
}
