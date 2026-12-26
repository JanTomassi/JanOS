#include "memory.h"
#include "pmm.h"
#include "page.h"

#define MAX_RAM_RANGES 64
#define MAX_RESERVATIONS 128
#define MAX_REGIONS 128
#define MAX_PAGES (UINT64_C(16) * 1024 * 1024 * 1024 / PAGE_SIZE)
#define WORD_BITS 64

struct interval {
	uint64_t start;
	uint64_t end;
};

struct region {
	uint64_t base;
	uint64_t end;
	size_t index;
};

/* The bitmap packs only the allocatable spans in physical address order. */
static struct region regions[MAX_REGIONS];
static uint64_t allocated[MAX_PAGES / WORD_BITS];
static size_t region_count;
static size_t free_count;
static size_t first_free_word;

/* Sort by start, then coalesce adjacent and overlapping byte ranges. */
static bool normalize(const struct phys_range *ranges, size_t count,
		      struct interval *spans, size_t *span_count)
{
	size_t used = 0;
	for (size_t i = 0; i < count; ++i) {
		uint64_t start = ranges[i].base;
		uint64_t size = ranges[i].size;
		if (!size)
			continue;
		if (size > UINT64_MAX - start)
			return false;

		size_t pos = used;
		while (pos && spans[pos - 1].start > start) {
			spans[pos] = spans[pos - 1];
			--pos;
		}
		spans[pos] = (struct interval){ .start = start, .end = start + size };
		++used;
	}

	size_t merged = 0;
	for (size_t i = 0; i < used; ++i) {
		if (!merged || spans[merged - 1].end < spans[i].start)
			spans[merged++] = spans[i];
		else if (spans[merged - 1].end < spans[i].end)
			spans[merged - 1].end = spans[i].end;
	}
	*span_count = merged;
	return true;
}

/* The exclusive PFN may be representable even if its byte address is not. */
static uint64_t pfn_up(uint64_t address)
{
	return address / PAGE_SIZE + !page_aligned(address);
}

static bool add_region(struct region *pending, size_t *count, size_t *pages,
		       uint64_t start, uint64_t end)
{
	if (*count == MAX_REGIONS || end - start > MAX_PAGES - *pages)
		return false;
	pending[*count] = (struct region){
		.base = start * PAGE_SIZE,
		.end = end * PAGE_SIZE,
		.index = *pages,
	};
	++*count;
	*pages += end - start;
	return true;
}

bool pmm_init(const struct phys_range *ram, size_t ram_count,
	      const struct phys_range *reserved, size_t reserved_count)
{
	if (ram_count > MAX_RAM_RANGES || reserved_count > MAX_RESERVATIONS ||
	    (ram_count && !ram) || (reserved_count && !reserved))
		return false;

	struct interval banks[MAX_RAM_RANGES], cuts[MAX_RESERVATIONS];
	size_t bank_count, cut_count;
	if (!normalize(ram, ram_count, banks, &bank_count) ||
	    !normalize(reserved, reserved_count, cuts, &cut_count))
		return false;

	for (size_t i = 0; i < cut_count; ++i) {
		cuts[i].start /= PAGE_SIZE;
		cuts[i].end = pfn_up(cuts[i].end);
	}

	struct region pending[MAX_REGIONS];
	size_t count = 0, pages = 0, cut = 0;
	for (size_t bank = 0; bank < bank_count; ++bank) {
		uint64_t start = pfn_up(banks[bank].start);
		uint64_t end = banks[bank].end / PAGE_SIZE;
		if (start >= end)
			continue;

		/* Keep a reservation that spans the end of this bank for the next one. */
		for (; cut < cut_count && cuts[cut].start < end; ++cut) {
			if (cuts[cut].end <= start)
				continue;
			if (start < cuts[cut].start &&
			    !add_region(pending, &count, &pages, start, cuts[cut].start))
				return false;
			start = cuts[cut].end;
			if (start >= end)
				break;
		}
		if (start < end && !add_region(pending, &count, &pages, start, end))
			return false;
	}

	/* Publish only after every range and capacity check has passed. */
	memcpy(regions, pending, count * sizeof(*regions));
	memset(allocated, 0, (pages + WORD_BITS - 1) / WORD_BITS * sizeof(*allocated));
	region_count = count;
	free_count = pages;
	first_free_word = 0;
	return true;
}

static bool page_index(uint64_t physical, size_t *index)
{
	if (!page_aligned(physical))
		return false;

	for (size_t i = 0; i < region_count; ++i) {
		if (physical < regions[i].base)
			break;
		if (physical < regions[i].end) {
			*index = regions[i].index + (physical - regions[i].base) / PAGE_SIZE;
			return true;
		}
	}
	return false;
}

bool pmm_alloc(uint64_t *physical)
{
	if (!physical || !free_count)
		return false;

	/* A free managed page must occur before any padding in the last word. */
	while (allocated[first_free_word] == UINT64_MAX)
		++first_free_word;
	unsigned bit = __builtin_ctzll(~allocated[first_free_word]);
	size_t index = first_free_word * WORD_BITS + bit;
	size_t region = 0;
	while (region + 1 < region_count && regions[region + 1].index <= index)
		++region;

	allocated[first_free_word] |= UINT64_C(1) << bit;
	--free_count;
	*physical = regions[region].base + (index - regions[region].index) * PAGE_SIZE;
	return true;
}

bool pmm_free(uint64_t physical)
{
	size_t index;
	if (!page_index(physical, &index))
		return false;

	size_t word = index / WORD_BITS;
	uint64_t mask = UINT64_C(1) << (index % WORD_BITS);
	if (!(allocated[word] & mask))
		return false;
	allocated[word] &= ~mask;
	if (word < first_free_word)
		first_free_word = word;
	++free_count;
	return true;
}

size_t pmm_free_pages(void)
{
	return free_count;
}

bool pmm_manages(uint64_t physical)
{
	size_t index;
	return page_index(physical, &index);
}

bool pmm_allocated(uint64_t physical)
{
	size_t index;
	return page_index(physical, &index) &&
	       (allocated[index / WORD_BITS] & (UINT64_C(1) << (index % WORD_BITS)));
}
