#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct phys_range {
	uint64_t base;
	uint64_t size;
};

/*
 * Use the union of RAM byte ranges, rounded inward to whole pages, and
 * exclude any page touched by a reservation. Ignore empty ranges.
 *
 * Bootstrap limits: 64 RAM inputs, 128 reservation inputs, and 128
 * allocatable spans totaling at most 16 GiB. Gaps take no bitmap space.
 * A nonzero count with a null array, an overflowing base + size, or a
 * limit violation returns false and leaves the previous state intact.
 * On success the state is replaced, even if the new map contains no pages.
 * Only initialize when no allocations from the previous map are in use.
 * Callers must serialize all PMM operations.
 */
bool pmm_init(const struct phys_range *ram, size_t ram_count,
	      const struct phys_range *reserved, size_t reserved_count);

/* Allocate the lowest free page. Failure leaves *physical unchanged. */
bool pmm_alloc(uint64_t *physical);

/* Fail unless physical is an aligned, currently allocated managed page. */
bool pmm_free(uint64_t physical);
size_t pmm_free_pages(void);

/* True for an aligned managed page, whether free or allocated. */
bool pmm_manages(uint64_t physical);
bool pmm_allocated(uint64_t physical);
