#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PAGE_SHIFT 12
#define PAGE_SIZE (1ul << PAGE_SHIFT)
#define PAGE_MASK (PAGE_SIZE - 1)

static inline bool page_aligned(uint64_t address)
{
	return (address & PAGE_MASK) == 0;
}

static inline uint64_t page_down(uint64_t address)
{
	return address & ~(uint64_t)PAGE_MASK;
}

static inline bool page_up(uint64_t address, uint64_t *aligned)
{
	if (address > UINT64_MAX - PAGE_MASK)
		return false;
	*aligned = page_down(address + PAGE_MASK);
	return true;
}
