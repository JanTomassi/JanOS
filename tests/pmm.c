#include "pmm.h"
#include "page.h"

#include <assert.h>

static void expect_alloc(uint64_t expected)
{
	uint64_t physical = UINT64_MAX;
	assert(pmm_alloc(&physical));
	assert(physical == expected);
	assert(pmm_manages(physical));
	assert(pmm_allocated(physical));
}

static void test_ranges(void)
{
	const uint64_t high = UINT64_C(0x100000000);
	const struct phys_range ram[] = {
		{ high, 4 * PAGE_SIZE },
		{ PAGE_SIZE + PAGE_SIZE / 2, 4 * PAGE_SIZE + PAGE_SIZE / 2 },
		{ 8 * PAGE_SIZE + 1, 3 * PAGE_SIZE },
		{ 3 * PAGE_SIZE, PAGE_SIZE },
		{ PAGE_SIZE, PAGE_SIZE / 2 },
		{ UINT64_MAX, 0 },
	};
	const struct phys_range reservations[] = {
		{ high + 2 * PAGE_SIZE, PAGE_SIZE },
		{ 5 * PAGE_SIZE + 1, 4 * PAGE_SIZE },
		{ 3 * PAGE_SIZE - 4, 2 },
		{ 2 * PAGE_SIZE + 5, PAGE_SIZE - 4 },
		{ 11 * PAGE_SIZE + 1, 2 * PAGE_SIZE },
		{ high + PAGE_SIZE, 0 },
	};
	const uint64_t expected[] = {
		PAGE_SIZE, 4 * PAGE_SIZE, 10 * PAGE_SIZE,
		high, high + PAGE_SIZE, high + 3 * PAGE_SIZE,
	};

	assert(pmm_init(ram, sizeof(ram) / sizeof(*ram),
			reservations, sizeof(reservations) / sizeof(*reservations)));
	assert(pmm_free_pages() == sizeof(expected) / sizeof(*expected));
	assert(!pmm_manages(0));
	assert(!pmm_manages(2 * PAGE_SIZE));
	assert(!pmm_manages(3 * PAGE_SIZE));
	assert(!pmm_manages(6 * PAGE_SIZE));
	assert(!pmm_manages(9 * PAGE_SIZE));
	assert(!pmm_manages(11 * PAGE_SIZE));
	assert(!pmm_manages(high + 2 * PAGE_SIZE));
	assert(pmm_manages(PAGE_SIZE));
	assert(!pmm_manages(PAGE_SIZE + 1));
	assert(!pmm_free(PAGE_SIZE));
	assert(!pmm_free(high + 2 * PAGE_SIZE));
	assert(!pmm_alloc(NULL));

	for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); ++i)
		expect_alloc(expected[i]);
	assert(pmm_free_pages() == 0);
	uint64_t physical = UINT64_MAX;
	assert(!pmm_alloc(&physical));
	assert(physical == UINT64_MAX);

	assert(!pmm_free(high + 1));
	assert(pmm_free(high));
	assert(!pmm_allocated(high));
	assert(pmm_free(4 * PAGE_SIZE));
	assert(!pmm_free(high));
	assert(pmm_free_pages() == 2);
	expect_alloc(4 * PAGE_SIZE);
	expect_alloc(high);
	for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); ++i)
		assert(pmm_free(expected[i]));
}

static void test_bitmap_words(void)
{
	const struct phys_range ram = { 0, 130 * PAGE_SIZE };
	assert(pmm_init(&ram, 1, NULL, 0));
	for (size_t i = 0; i < 130; ++i)
		expect_alloc(i * PAGE_SIZE);
	assert(pmm_free_pages() == 0);
	assert(pmm_free(129 * PAGE_SIZE));
	assert(pmm_free(64 * PAGE_SIZE));
	assert(pmm_free(63 * PAGE_SIZE));
	assert(pmm_free(0));
	expect_alloc(0);
	expect_alloc(63 * PAGE_SIZE);
	expect_alloc(64 * PAGE_SIZE);
	expect_alloc(129 * PAGE_SIZE);
	assert(pmm_free_pages() == 0);
	for (size_t i = 0; i < 130; ++i)
		assert(pmm_free(i * PAGE_SIZE));
}

static void test_init_atomicity_and_limits(void)
{
	const uint64_t gib = UINT64_C(1024) * 1024 * 1024;
	const struct phys_range ram = { 64 * gib, 16 * gib };
	const struct phys_range overflowing = { UINT64_MAX, 1 };
	const struct phys_range oversized = { 0, 16 * gib + PAGE_SIZE };
	const struct phys_range fragmented = { 0, 257 * PAGE_SIZE };
	struct phys_range cuts[128];
	for (size_t i = 0; i < sizeof(cuts) / sizeof(*cuts); ++i)
		cuts[i] = (struct phys_range){ (2 * i + 1) * PAGE_SIZE, PAGE_SIZE };

	assert(pmm_init(&ram, 1, NULL, 0));
	assert(pmm_free_pages() == ram.size / PAGE_SIZE);
	expect_alloc(ram.base);
	assert(!pmm_init(NULL, 1, NULL, 0));
	assert(!pmm_init(&ram, 1, NULL, 1));
	assert(!pmm_init(cuts, 65, NULL, 0));
	assert(!pmm_init(&ram, 1, cuts, 129));
	assert(!pmm_init(&overflowing, 1, NULL, 0));
	assert(!pmm_init(&ram, 1, &overflowing, 1));
	assert(!pmm_init(&oversized, 1, NULL, 0));
	assert(!pmm_init(&fragmented, 1, cuts, sizeof(cuts) / sizeof(*cuts)));
	assert(pmm_free_pages() == ram.size / PAGE_SIZE - 1);
	assert(!pmm_manages(0));
	assert(pmm_manages(ram.base + ram.size - PAGE_SIZE));
	assert(pmm_free(ram.base));
	assert(!pmm_free(ram.base));
	expect_alloc(ram.base);
	assert(pmm_free(ram.base));

	/* Capacity is for usable pages, not RAM hidden by reservations. */
	const struct phys_range excluded = { 0, PAGE_SIZE };
	assert(pmm_init(&oversized, 1, &excluded, 1));
	assert(pmm_free_pages() == ram.size / PAGE_SIZE);
	expect_alloc(PAGE_SIZE);
	assert(pmm_free(PAGE_SIZE));
}

static void test_upper_boundary_and_empty_map(void)
{
	const uint64_t top_page = UINT64_MAX - PAGE_SIZE + 1;
	const struct phys_range ram = { top_page - 3 * PAGE_SIZE, 4 * PAGE_SIZE - 1 };
	const struct phys_range reservation = { top_page - 1, PAGE_SIZE };

	assert(pmm_init(&ram, 1, &reservation, 1));
	assert(pmm_free_pages() == 2);
	assert(!pmm_manages(top_page - PAGE_SIZE));
	assert(!pmm_manages(top_page));
	expect_alloc(ram.base);
	expect_alloc(ram.base + PAGE_SIZE);
	assert(pmm_free(ram.base));
	assert(pmm_free(ram.base + PAGE_SIZE));

	assert(pmm_init(NULL, 0, NULL, 0));
	assert(pmm_free_pages() == 0);
	assert(!pmm_manages(ram.base));
	uint64_t physical = UINT64_MAX;
	assert(!pmm_alloc(&physical));
	assert(physical == UINT64_MAX);
}

int main(void)
{
	assert(pmm_free_pages() == 0);
	assert(!pmm_manages(0));
	assert(!pmm_free(0));
	assert(!pmm_alloc(NULL));

	test_ranges();
	test_bitmap_words();
	test_init_atomicity_and_limits();
	test_upper_boundary_and_empty_map();
	return 0;
}
