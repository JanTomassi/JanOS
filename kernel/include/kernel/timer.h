#pragma once

#include <stddef.h>
#include <stdint.h>

extern size_t GLOBAL_TICK;

static inline uint32_t timer_current_tick(void)
{
	return (uint32_t)__atomic_load_n(&GLOBAL_TICK, __ATOMIC_RELAXED);
}
