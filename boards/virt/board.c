#include "board.h"

/* QEMU virt, GICv2, single CPU, non-secure boot. */
#define UART 0x09000000ul
#define GICD 0x08000000ul
#define GICC 0x08010000ul
#define TIMER_IRQ 27
#define REG(base, offset) (*(volatile uint32_t *)((base) + (offset)))

void console_put(char c)
{
	if (c == '\n')
		console_put('\r');
	while (REG(UART, 0x18) & (1u << 5))
		;
	REG(UART, 0) = (unsigned char)c;
}

char console_get(void)
{
	while (REG(UART, 0x18) & (1u << 4))
		;
	return (char)REG(UART, 0);
}

void interrupt_init(void)
{
	REG(GICD, 0) = 0;
	REG(GICD, 0x100) = 1u << TIMER_IRQ;
	REG(GICC, 4) = 0xff;
	REG(GICC, 0) = 1;
	REG(GICD, 0) = 1;
	__asm__ volatile("dsb sy; isb" ::: "memory");
}

uint32_t interrupt_ack(void)
{
	return REG(GICC, 0xc);
}

int is_timer_irq(uint32_t token)
{
	return (token & 1023) == TIMER_IRQ;
}

void interrupt_finish(uint32_t token)
{
	REG(GICC, 0x10) = token;
}
