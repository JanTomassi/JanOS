#include "board.h"
#include "boot_memory.h"
#include "layout.h"
#include "page.h"

/* QEMU virt, GICv2, single CPU, non-secure boot. */
#define UART 0x09000000ul
#define GICD 0x08000000ul
#define GICC 0x08010000ul
#define TIMER_IRQ 27
#define REG(base, offset) (*(volatile uint32_t *)((base) + (offset)))

extern char __stack_top[];
uint64_t board_ram_base, board_ram_end;

bool board_memory_init(uintptr_t dtb)
{
	struct boot_memory memory;
	if (dtb < BOARD_RAM_BASE || (dtb & 7) ||
	    !boot_memory_read(&memory, (const void *)dtb, 2 * 1024 * 1024) ||
	    memory.ram_count != 1 || memory.ram[0].base != BOARD_RAM_BASE ||
	    memory.reserved_count > BOOT_RANGE_LIMIT - 2)
		return false;

	uint64_t end = memory.ram[0].base + memory.ram[0].size;
	if (!page_aligned(end) || end < (uintptr_t)__stack_top ||
	    dtb >= end || memory.dtb_size > end - dtb)
		return false;
	/* Keep the firmware's startup area before the kernel and the image,
	 * including BSS and the boot stack. The DTB can live anywhere in RAM. */
	memory.reserved[memory.reserved_count++] = (struct phys_range){
		BOARD_RAM_BASE, (uintptr_t)__stack_top - BOARD_RAM_BASE
	};
	memory.reserved[memory.reserved_count++] = (struct phys_range){dtb, memory.dtb_size};
	if (!pmm_init(memory.ram, memory.ram_count, memory.reserved, memory.reserved_count))
		return false;
	board_ram_base = BOARD_RAM_BASE;
	board_ram_end = end;
	return true;
}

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
