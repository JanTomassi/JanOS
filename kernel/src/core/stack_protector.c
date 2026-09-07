#include <kernel/crash_dump.h>
#include <kernel/stack_protector.h>

#include <stdint.h>

volatile uintptr_t __stack_chk_guard = (uintptr_t)0xa5f03c69u;

__attribute__((no_stack_protector)) void stack_protector_init(void)
{
	uint32_t low;
	uint32_t high;
	__asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
	__stack_chk_guard = (uintptr_t)((low ^ high ^ 0x9e3779b9u) | 0x01010101u);
}

__attribute__((noreturn, no_stack_protector)) void __stack_chk_fail(void)
{
	crash_dump_stack_failure((uintptr_t)__builtin_return_address(0));
	for (;;) {
		__asm__ volatile("cli; hlt" ::: "memory", "cc");
	}
}

__attribute__((noreturn, no_stack_protector)) void __stack_chk_fail_local(void)
{
	__stack_chk_fail();
}
