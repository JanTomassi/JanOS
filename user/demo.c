#include "abi.h"
#include <stdint.h>

static uint64_t call(enum syscall number, uint64_t arg)
{
	register uint64_t x8 __asm__("x8") = number;
	register uint64_t x0 __asm__("x0") = arg;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
	return x0;
}

static void exit_task(uint64_t status)
{
	call(SYS_EXIT, status);
	__builtin_unreachable();
}

void pingpong(uint64_t id)
{
	/* Same virtual stack address in both tasks, distinct backing pages. */
	volatile uint64_t cookie = id + 42;
	while (!call(SYS_TICKS, 0))
		;
	for (unsigned i = 0; i < ROUNDS; ++i) {
		if (id == 0) {
			call(SYS_SEND, 2 * i);
			if (call(SYS_RECEIVE, 0) != 2 * i + 1)
				exit_task(1);
		} else {
			uint64_t value = call(SYS_RECEIVE, 0);
			if (value != 2 * i)
				exit_task(2);
			call(SYS_SEND, value + 1);
		}
		if (cookie != id + 42)
			exit_task(3);
	}
	exit_task(0);
}

void probe(uint64_t address)
{
	(void)*(volatile uint64_t *)address;
	exit_task(4);
}
