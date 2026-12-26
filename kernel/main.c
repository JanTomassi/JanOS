#include "arch.h"
#include "board.h"
#include "kernel.h"
#include "layout.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"

void print(const char *text)
{
	while (*text)
		console_put(*text++);
}

void print_hex(uint64_t n)
{
	print("0x");
	for (int i = 60; i >= 0; i -= 4)
		console_put("0123456789abcdef"[(n >> i) & 15]);
}

void panic(const char *reason)
{
	print("\nPANIC: ");
	print(reason);
	print("\n");
	arch_halt();
}

void kernel_main(uintptr_t dtb, uint64_t entry_el)
{
	print("JanOS / AArch64 / " BOARD_NAME "\n");
	print(entry_el == 8 ? "entry EL2 -> EL1\n" : "entry EL1\n");
	if (!board_memory_init(dtb))
		panic("unable to initialize physical memory from DTB");
	print("PMM ready; RAM bytes=");
	print_hex(board_ram_end - board_ram_base);
	print(" free pages=");
	print_hex(pmm_free_pages());
	print("\n");
	arch_init();
	if (!vmm_self_test())
		panic("virtual memory self-test failed");
	print("PASS VMM mappings and reclamation\n");
	interrupt_init();
	run_probes(VMM_USER_STACK_GUARD);
	run_demo();
	print("Kernel monitor: help, pingpong, probe\n");
	for (;;) {
		print("jan> ");
		char line[64];
		unsigned n = 0;
		for (;;) {
			char c = console_get();
			if (c == '\r' || c == '\n')
				break;
			if ((c == '\b' || c == 127) && n) {
				print("\b \b");
				--n;
			} else if (c >= ' ' && c <= '~' && n < sizeof(line) - 1) {
				line[n++] = c;
				console_put(c);
			}
		}
		line[n] = 0;
		print("\n");
		if (!strcmp(line, "pingpong"))
			run_demo();
		else if (!strcmp(line, "probe"))
			run_probes(VMM_USER_STACK_GUARD);
		else if (!strcmp(line, "help"))
			print("help: list commands\npingpong: run IPC test\nprobe: test EL0 isolation\n");
		else if (n)
			print("unknown command\n");
	}
}
