#include <kernel/process/address_space.h>

#include <kernel/allocator.h>
#include <kernel/vir_mem.h>
#include <kernel/trace.h>
#include <list.h>
#include <string.h>
#include <kernel/spinlock.h>

#define USER_ADDRESS_START 0x00100000u
#define USER_ADDRESS_LIMIT 0xc0000000u

struct address_mapping {
	struct address_space *space;
	struct vmm_entry *virtual_range;
	struct list_head physical_pages;
	struct list_head list;
	bool borrowed;
	uintptr_t borrowed_physical;
};

struct address_page {
	fatptr_t physical;
	bool owned;
	struct list_head list;
};

struct address_space {
	uint32_t id;
	fatptr_t page_directory;
	struct list_head mappings;
	uintptr_t next_user_address;
};

static struct address_mapping *find_mapping(struct address_space *space,
									uintptr_t address)
{
	list_for_each(&space->mappings) {
		struct address_mapping *mapping = list_entry(it, struct address_mapping, list);
		uintptr_t start = (uintptr_t)mapping->virtual_range->ptr;
		if (address >= start && address < start + mapping->virtual_range->size)
			return mapping;
	}
	return nullptr;
}

static bool mapping_overlaps(const struct address_space *space, uintptr_t start,
	                            uintptr_t end);

static bool find_free_address(const struct address_space *space, size_t size,
	                           uintptr_t *address)
{
	if (space == nullptr || address == nullptr || size == 0)
		return false;
	uintptr_t candidate = round_up_to_page(space->next_user_address);
	for (;;) {
		if (candidate < USER_ADDRESS_START || candidate >= USER_ADDRESS_LIMIT ||
			size > USER_ADDRESS_LIMIT - candidate)
			return false;
		uintptr_t end = candidate + size;
		uintptr_t next = candidate;
		bool overlap = false;
		list_for_each(&space->mappings) {
			const struct address_mapping *mapping =
				list_entry(it, const struct address_mapping, list);
			uintptr_t mapping_start = (uintptr_t)mapping->virtual_range->ptr;
			uintptr_t mapping_end = mapping_start + mapping->virtual_range->size;
			if (candidate < mapping_end && mapping_start < end) {
				overlap = true;
				if (mapping_end > next)
					next = mapping_end;
			}
		}
		if (!overlap) {
			*address = candidate;
			return true;
		}
		candidate = round_up_to_page(next);
		if (candidate == 0)
			return false;
	}
}

static bool copy_bytes(struct address_space *space, uintptr_t address,
					 const void *source, size_t size, bool zero)
{
	while (size != 0) {
		struct address_mapping *mapping = find_mapping(space, address);
		if (mapping == nullptr)
			return false;
		uintptr_t start = (uintptr_t)mapping->virtual_range->ptr;
		size_t offset = address - start;
		size_t page_index = offset / PAGE_SIZE;
		size_t in_page = offset & (PAGE_SIZE - 1);
		size_t chunk = PAGE_SIZE - in_page;
		if (chunk > size)
			chunk = size;
		fatptr_t physical;
		if (mapping->borrowed) {
			physical = (fatptr_t){
				.ptr = (void *)(mapping->borrowed_physical + page_index * PAGE_SIZE),
				.len = PAGE_SIZE,
			};
		} else {
			struct address_page *page = nullptr;
			size_t index = 0;
			list_for_each(&mapping->physical_pages) {
				if (index++ == page_index) {
					page = list_entry(it, struct address_page, list);
					break;
				}
			}
			if (page == nullptr)
				return false;
			physical = page->physical;
		}
		struct vmm_entry *temporary = vmm_alloc(PAGE_SIZE,
			VMM_ENTRY_PRESENT_BIT | VMM_ENTRY_READ_WRITE_BIT);
		if (temporary == nullptr)
			return false;
		map_pages(&physical, temporary);
		if (zero)
			memset((uint8_t *)temporary->ptr + in_page, 0, chunk);
		else
			memcpy((uint8_t *)temporary->ptr + in_page, source, chunk);
		unmap_page(nullptr, temporary->ptr);
		vmm_free(temporary->ptr);
		if (!zero)
			source = (const uint8_t *)source + chunk;
		address += chunk;
		size -= chunk;
	}
	return true;
}

static allocator_t object_allocator;
static bool allocator_ready;
/* Temporary mappings use shared kernel page tables and must be serialized. */
static spinlock_t address_space_lock = { 0 };
static uint32_t next_address_space_id = 1;

static void ensure_allocator(void)
{
	if (!allocator_ready) {
		object_allocator = get_slab_allocator();
		allocator_ready = true;
	}
}

static void *object_alloc(size_t size)
{
	ensure_allocator();
	return object_allocator.alloc(size).ptr;
}

static void object_free(void *ptr, size_t size)
{
	if (ptr != nullptr)
		object_allocator.free((fatptr_t){ .ptr = ptr, .len = size });
}

struct address_space *address_space_create(void)
{
	struct address_space *space = object_alloc(sizeof(*space));
	if (space == nullptr)
		return nullptr;

	if (!vmm_page_directory_create(&space->page_directory)) {
		object_free(space, sizeof(*space));
		return nullptr;
	}
	uint32_t flags = spin_lock_irqsave(&address_space_lock);
	space->id = next_address_space_id++;
	if (space->id == 0)
		space->id = next_address_space_id++;
	spin_unlock_irqrestore(&address_space_lock, flags);
	RESET_LIST_ITEM(&space->mappings);
	space->next_user_address = USER_ADDRESS_START;
	return space;
}

uint32_t address_space_id(const struct address_space *space)
{
	return space == nullptr ? 0 : space->id;
}

bool address_space_activate(struct address_space *space)
{
	if (space == nullptr)
		return false;
	uint32_t old_cr3;
	__asm__ volatile("mov %%cr3, %0" : "=r"(old_cr3) : : "memory");
	bool result = vmm_page_directory_activate(&space->page_directory);
	if (result) {
		uint32_t new_cr3;
		__asm__ volatile("mov %%cr3, %0" : "=r"(new_cr3) : : "memory");
		if (old_cr3 != new_cr3)
			trace_emit(TRACE_CR3_SWITCH, TRACE_FLAG_NONE,
				(struct trace_context){ 0 }, old_cr3, new_cr3,
				space->id, 0, 0, 0);
	}
	return result;
}

const fatptr_t *address_space_page_directory(const struct address_space *space)
{
	return space == nullptr ? nullptr : &space->page_directory;
}

bool address_space_map(struct address_space *space, size_t size, uint16_t flags,
                       void **address)
{
	if (space == nullptr || address == nullptr || size == 0 ||
	    (size & (PAGE_SIZE - 1)) != 0)
		return false;

	uintptr_t candidate;
	if (!find_free_address(space, size, &candidate))
		return false;
	if (!address_space_map_at(space, candidate, size, flags, address))
		return false;
	space->next_user_address = candidate + size;
	return true;
}

static bool mapping_overlaps(const struct address_space *space, uintptr_t start,
	                            uintptr_t end)
{
	list_for_each(&space->mappings) {
		const struct address_mapping *mapping =
			list_entry(it, const struct address_mapping, list);
		uintptr_t mapping_start = (uintptr_t)mapping->virtual_range->ptr;
		uintptr_t mapping_end = mapping_start + mapping->virtual_range->size;
		if (start < mapping_end && mapping_start < end)
			return true;
	}
	return false;
}

static bool address_space_map_at_kind(struct address_space *space, uintptr_t address,
	                                    uintptr_t physical_address, size_t size,
	                                    uint16_t flags, bool borrowed, void **mapped)
{
	if (space == nullptr || mapped == nullptr || size == 0 ||
		(address & (PAGE_SIZE - 1)) != 0 || (size & (PAGE_SIZE - 1)) != 0 ||
		(flags & VMM_ENTRY_USER_SUPER_BIT) == 0 || address < PAGE_SIZE ||
		address >= USER_ADDRESS_LIMIT || size > USER_ADDRESS_LIMIT - address ||
		(borrowed && ((physical_address & (PAGE_SIZE - 1)) != 0 ||
			physical_address < PAGE_SIZE || size > UINTPTR_MAX - physical_address)) ||
		mapping_overlaps(space, address, address + size))
		return false;

	struct address_mapping *mapping = object_alloc(sizeof(*mapping));
	if (mapping == nullptr)
		return false;
	mapping->virtual_range = object_alloc(sizeof(*mapping->virtual_range));
	if (mapping->virtual_range == nullptr) {
		object_free(mapping, sizeof(*mapping));
		return false;
	}
	*mapping->virtual_range = (struct vmm_entry){
		.ptr = (void *)address,
		.size = size,
		.flags = flags | VMM_ENTRY_PRESENT_BIT,
	};
	mapping->space = space;
	mapping->borrowed = borrowed;
	mapping->borrowed_physical = physical_address;
	RESET_LIST_ITEM(&mapping->virtual_range->list);
	*mapped = mapping->virtual_range->ptr;
	RESET_LIST_ITEM(&mapping->physical_pages);
	struct address_page *page = nullptr;
	size_t mapped_pages = 0;
	for (size_t offset = 0; offset < size; offset += PAGE_SIZE) {
		if (borrowed) {
			fatptr_t physical = {
				.ptr = (void *)(physical_address + offset),
				.len = PAGE_SIZE,
			};
			struct vmm_entry one_page = { .ptr = (void *)(address + offset),
				.size = PAGE_SIZE, .flags = flags | VMM_ENTRY_PRESENT_BIT };
			RESET_LIST_ITEM(&one_page.list);
			if (!vmm_page_directory_map(&space->page_directory, &physical,
		                            address + offset, one_page.flags))
				goto fail;
			++mapped_pages;
			continue;
		}
		page = object_alloc(sizeof(*page));
		if (page == nullptr)
			goto fail;
		page->physical = borrowed
			? (fatptr_t){ .ptr = (void *)(physical_address + offset), .len = PAGE_SIZE }
			: phy_mem_alloc(PAGE_SIZE, PHY_MEM_ALLOC_HIGH);
		page->owned = !borrowed;
		if (page->physical.ptr == nullptr)
			goto fail;
		struct vmm_entry one_page = { .ptr = (void *)(address + offset), .size = PAGE_SIZE,
			.flags = flags | VMM_ENTRY_PRESENT_BIT };
		RESET_LIST_ITEM(&one_page.list);
		if (!vmm_page_directory_map(&space->page_directory, &page->physical,
			                            address + offset, one_page.flags))
			goto fail;
		/* Keep physical pages in virtual-address order for indexed copies. */
		list_add(&page->list, mapping->physical_pages.prev);
		++mapped_pages;
		page = nullptr;
	}
	list_add(&mapping->list, &space->mappings);
	trace_emit(TRACE_MAP, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		(uint32_t)address, (uint32_t)size, flags, space->id,
		(uint32_t)physical_address, borrowed ? 1 : 0);
	return true;

fail:
	if (page != nullptr && page->owned && page->physical.ptr != nullptr)
		phy_mem_free(page->physical);
	if (page != nullptr)
		object_free(page, sizeof(*page));
	for (uintptr_t mapped = address; mapped < address + mapped_pages * PAGE_SIZE;
	     mapped += PAGE_SIZE)
		(void)vmm_page_directory_unmap(&mapping->space->page_directory, mapped);
	while (mapping->physical_pages.next != &mapping->physical_pages) {
		struct address_page *old = list_pop_entry(&mapping->physical_pages,
			struct address_page, list);
		if (old->owned)
			phy_mem_free(old->physical);
		object_free(old, sizeof(*old));
	}
	object_free(mapping->virtual_range, sizeof(*mapping->virtual_range));
	object_free(mapping, sizeof(*mapping));
	return false;
}

bool address_space_map_at(struct address_space *space, uintptr_t address,
	                          size_t size, uint16_t flags, void **mapped)
{
	return address_space_map_at_kind(space, address, 0, size, flags, false, mapped);
}

bool address_space_map_borrowed_at(struct address_space *space, uintptr_t address,
	                                  uintptr_t physical_address, size_t size,
	                                  uint16_t flags, void **mapped)
{
	return address_space_map_at_kind(space, address, physical_address, size,
	                                flags, true, mapped);
}

bool address_space_map_borrowed(struct address_space *space, uintptr_t physical_address,
                               size_t size, uint16_t flags, void **mapped)
{
	if (space == nullptr || mapped == nullptr || size == 0 ||
	    (size & (PAGE_SIZE - 1)) != 0)
		return false;
	uintptr_t candidate;
	if (!find_free_address(space, size, &candidate))
		return false;
	if (!address_space_map_borrowed_at(space, candidate, physical_address, size,
	                                  flags, mapped))
		return false;
	space->next_user_address = candidate + size;
	return true;
}

bool address_space_protect(struct address_space *space, uintptr_t address,
						   size_t size, uint16_t flags)
{
	if (space == nullptr || size == 0 || (address & (PAGE_SIZE - 1)) != 0 ||
		(size & (PAGE_SIZE - 1)) != 0)
		return false;
	struct address_mapping *mapping = find_mapping(space, address);
	if (mapping == nullptr || address + size >
		(uintptr_t)mapping->virtual_range->ptr + mapping->virtual_range->size)
		return false;
	for (size_t offset = 0; offset < size; offset += PAGE_SIZE)
		if (!vmm_page_directory_protect(&space->page_directory, address + offset, flags))
			return false;
	mapping->virtual_range->flags = flags | VMM_ENTRY_PRESENT_BIT;
	trace_emit(TRACE_MAP, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		(uint32_t)address, (uint32_t)size, flags, space->id, 1, 0);
	return true;
}

bool address_space_validate(const struct address_space *space, uintptr_t address,
	                           size_t size, uint16_t required_flags)
{
	uint32_t irq_flags = spin_lock_irqsave(&address_space_lock);
	if (space == nullptr || size == 0 || address < PAGE_SIZE ||
	    address >= USER_ADDRESS_LIMIT || size > USER_ADDRESS_LIMIT - address)
		goto invalid;
	uintptr_t page = round_down_to_page(address);
	uintptr_t end = round_up_to_page(address + size);
	if (end == 0 || end > USER_ADDRESS_LIMIT)
		goto invalid;
	for (; page < end; page += PAGE_SIZE) {
		if (find_mapping((struct address_space *)space, page) == nullptr)
			goto invalid;
		uint16_t page_flags;
		if (!vmm_page_directory_get_flags(&space->page_directory, page, &page_flags) ||
		    (page_flags & required_flags) != required_flags)
			goto invalid;
	}
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
	return true;

invalid:
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
	return size == 0;
}

bool address_space_copy_from(struct address_space *space, void *destination,
	                           uintptr_t address, size_t size)
{
	uint32_t irq_flags = spin_lock_irqsave(&address_space_lock);
	if (space == nullptr || destination == nullptr || size == 0) {
		spin_unlock_irqrestore(&address_space_lock, irq_flags);
		return size == 0;
	}
	while (size != 0) {
		struct address_mapping *mapping = find_mapping(space, address);
		if (mapping == nullptr)
			goto invalid;
		uintptr_t start = (uintptr_t)mapping->virtual_range->ptr;
		size_t offset = address - start;
		size_t page_index = offset / PAGE_SIZE;
		size_t in_page = offset & (PAGE_SIZE - 1);
		size_t chunk = PAGE_SIZE - in_page;
		if (chunk > size)
			chunk = size;
		fatptr_t physical;
		if (mapping->borrowed) {
			physical = (fatptr_t){
				.ptr = (void *)(mapping->borrowed_physical + page_index * PAGE_SIZE),
				.len = PAGE_SIZE,
			};
		} else {
			struct address_page *page = nullptr;
			size_t index = 0;
			list_for_each(&mapping->physical_pages) {
				if (index++ == page_index) {
					page = list_entry(it, struct address_page, list);
					break;
				}
			}
			if (page == nullptr)
				goto invalid;
			physical = page->physical;
		}
		struct vmm_entry *temporary = vmm_alloc(PAGE_SIZE,
			VMM_ENTRY_PRESENT_BIT | VMM_ENTRY_READ_WRITE_BIT);
		if (temporary == nullptr)
			goto invalid;
		map_pages(&physical, temporary);
		memcpy(destination, (uint8_t *)temporary->ptr + in_page, chunk);
		unmap_page(nullptr, temporary->ptr);
		vmm_free(temporary->ptr);
		destination = (uint8_t *)destination + chunk;
		address += chunk;
		size -= chunk;
	}
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
	return true;

invalid:
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
	return false;
}

bool address_space_copy_to(struct address_space *space, uintptr_t address,
							   const void *source, size_t size)
{
	uint32_t irq_flags = spin_lock_irqsave(&address_space_lock);
	bool result = space != nullptr && (source != nullptr || size == 0) &&
		copy_bytes(space, address, source, size, false);
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
	return result;
}

bool address_space_zero(struct address_space *space, uintptr_t address, size_t size)
{
	uint32_t irq_flags = spin_lock_irqsave(&address_space_lock);
	bool result = space != nullptr && copy_bytes(space, address, nullptr, size, true);
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
	return result;
}

bool address_space_unmap(struct address_space *space, void *address)
{
	if (space == nullptr || address == nullptr)
		return false;
	for (struct list_head *it = space->mappings.next; it != &space->mappings;
	     it = it->next) {
		struct address_mapping *mapping = list_entry(it, struct address_mapping, list);
		if (mapping->virtual_range->ptr != address)
			continue;
		size_t size = mapping->virtual_range->size;
		uint16_t flags = mapping->virtual_range->flags;
		list_rm(&mapping->list);
		uintptr_t mapped = (uintptr_t)address;
		for (size_t offset = 0; offset < mapping->virtual_range->size; offset += PAGE_SIZE)
			(void)vmm_page_directory_unmap(&space->page_directory, mapped + offset);
		while (mapping->physical_pages.next != &mapping->physical_pages) {
		struct address_page *page = list_pop_entry(&mapping->physical_pages,
			struct address_page, list);
			if (page->owned)
				phy_mem_free(page->physical);
			object_free(page, sizeof(*page));
		}
		object_free(mapping->virtual_range, sizeof(*mapping->virtual_range));
		object_free(mapping, sizeof(*mapping));
		trace_emit(TRACE_UNMAP, TRACE_FLAG_NONE, (struct trace_context){ 0 },
			(uint32_t)(uintptr_t)address, (uint32_t)size, flags,
			space->id, 0, 0);
		return true;
	}
	return false;
}

void address_space_get_stats(const struct address_space *space,
                             struct address_space_stats *stats)
{
	if (stats == nullptr)
		return;
	*stats = (struct address_space_stats){ 0 };
	if (space == nullptr)
		return;
	uint32_t irq_flags = spin_lock_irqsave(&address_space_lock);
	stats->metadata_bytes = PAGE_SIZE;
	list_for_each(&space->mappings) {
		const struct address_mapping *mapping =
			list_entry(it, const struct address_mapping, list);
		stats->virtual_bytes += mapping->virtual_range->size;
		++stats->mapping_count;
		stats->metadata_bytes += sizeof(*mapping) +
			sizeof(*mapping->virtual_range);
		if (mapping->borrowed) {
			stats->borrowed_bytes += mapping->virtual_range->size;
			continue;
		}
		list_for_each(&mapping->physical_pages) {
			const struct address_page *page =
				list_entry(it, const struct address_page, list);
			stats->owned_bytes += page->physical.len;
			stats->metadata_bytes += sizeof(*page);
		}
	}
	spin_unlock_irqrestore(&address_space_lock, irq_flags);
}

void address_space_destroy(struct address_space *space)
{
	if (space == nullptr)
		return;
	while (space->mappings.next != &space->mappings) {
		struct address_mapping *mapping = list_first_entry(&space->mappings,
			struct address_mapping, list);
		address_space_unmap(space, mapping->virtual_range->ptr);
	}
	if (vmm_page_directory_is_active(&space->page_directory)) {
		const fatptr_t *kernel = vmm_kernel_page_directory();
		if (kernel != nullptr)
			(void)vmm_page_directory_activate(kernel);
	}
	(void)vmm_page_directory_destroy(space->page_directory);
	object_free(space, sizeof(*space));
}
