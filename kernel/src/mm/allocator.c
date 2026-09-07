#include <kernel/allocator.h>
#include <kernel/mem_allocs.h>
#include <kernel/vir_mem.h>
#include <kernel/phy_mem.h>
#include <kernel/display.h>
#include <kernel/spinlock.h>
#include <kernel/trace.h>
#include <kernel/process/process.h>
#include <arch/i386/smp.h>
#include <string.h>

typedef mem_malloc_tag_t malloc_tag_t;
typedef mem_phy_mem_link_t phy_mem_link_t;
typedef mem_phy_mem_tag_t phy_mem_tag_t;

static bool gpa_initialized = false;
static malloc_tag_t *gpa_allocs = nullptr;
static spinlock_t allocator_lock = { 0 };
static uint32_t allocator_lock_depth[16];

static uint8_t allocator_cpu_index(void)
{
	uint8_t cpu = smp_current_cpu_index();
	return cpu >= 16 ? 0 : cpu;
}

#ifdef JANOS_DEBUG_STACK
#define DEBUG_ALLOCATION_LIMIT 1024u
#define DEBUG_REDZONE_SIZE 16u
#define DEBUG_REDZONE_BYTE 0xd3u

struct debug_allocation {
	bool used;
	bool freed;
	uint32_t id;
	void *address;
	size_t size;
	uint32_t owner_pid;
	uint8_t owner_cpu;
	uintptr_t allocate_pc;
	uintptr_t free_pc;
};

static struct debug_allocation debug_allocations[DEBUG_ALLOCATION_LIMIT];

static struct debug_allocation *debug_allocation_find(void *address)
{
	for (size_t i = 0; i < DEBUG_ALLOCATION_LIMIT; ++i)
		if (debug_allocations[i].used && debug_allocations[i].address == address)
			return &debug_allocations[i];
	return nullptr;
}

static struct debug_allocation *debug_allocation_add(void *address, size_t size,
	uintptr_t allocate_pc)
{
	struct debug_allocation *record = debug_allocation_find(address);
	if (record != nullptr && !record->freed)
		return nullptr;
	if (record == nullptr) {
		for (size_t i = 0; i < DEBUG_ALLOCATION_LIMIT; ++i) {
			if (debug_allocations[i].used && !debug_allocations[i].freed)
				continue;
			record = &debug_allocations[i];
			break;
		}
	}
	if (record == nullptr)
		return nullptr;
	struct process *process = process_current();
	*record = (struct debug_allocation){
		.used = true,
		.id = trace_allocation_id(),
		.address = address,
		.size = size,
		.owner_pid = process_pid(process),
		.owner_cpu = allocator_cpu_index(),
		.allocate_pc = allocate_pc,
	};
	return record;
}

static void debug_redzone_fill(void *address, size_t size)
{
	uint8_t *redzone = (uint8_t *)address + size;
	for (size_t i = 0; i < DEBUG_REDZONE_SIZE; ++i)
		redzone[i] = DEBUG_REDZONE_BYTE;
}

static size_t debug_redzone_bad_offset(const struct debug_allocation *record)
{
	const uint8_t *redzone = (const uint8_t *)record->address + record->size;
	for (size_t i = 0; i < DEBUG_REDZONE_SIZE; ++i)
		if (redzone[i] != DEBUG_REDZONE_BYTE)
			return i;
	return SIZE_MAX;
}

static void debug_allocation_emit_alloc(struct debug_allocation *record)
{
	if (record == nullptr)
		return;
	trace_emit(TRACE_ALLOC, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		record->id, (uint32_t)(uintptr_t)record->address,
		(uint32_t)record->size, 1, (uint32_t)record->allocate_pc,
		record->owner_pid);
}

#define DEBUG_QUARANTINE_LIMIT 32u

struct debug_quarantine_entry {
	void *address;
	uint32_t id;
	size_t size;
};

static struct debug_quarantine_entry debug_quarantine[DEBUG_QUARANTINE_LIMIT];
static size_t debug_quarantine_head;
static size_t debug_quarantine_count;

static void debug_poison(void *address, size_t size)
{
	uint8_t *bytes = address;
	for (size_t i = 0; i < size; ++i)
		bytes[i] = 0xa5u;
}

static bool debug_quarantine_add(void *address, uint32_t id, size_t size,
	void **evicted_address, size_t *evicted_size)
{
	if (evicted_address != nullptr)
		*evicted_address = nullptr;
	if (evicted_size != nullptr)
		*evicted_size = 0;
	if (debug_quarantine_count == DEBUG_QUARANTINE_LIMIT) {
		struct debug_quarantine_entry *oldest =
			&debug_quarantine[debug_quarantine_head];
		if (evicted_address != nullptr)
			*evicted_address = oldest->address;
		if (evicted_size != nullptr)
			*evicted_size = oldest->size;
		debug_quarantine_head =
			(debug_quarantine_head + 1) % DEBUG_QUARANTINE_LIMIT;
		--debug_quarantine_count;
	}
	size_t index = (debug_quarantine_head + debug_quarantine_count) %
		DEBUG_QUARANTINE_LIMIT;
	debug_quarantine[index] = (struct debug_quarantine_entry){
		.address = address, .id = id, .size = size,
	};
	++debug_quarantine_count;
	return true;
}
#endif

MODULE("Allocator");

uint32_t allocator_lock_acquire(void)
{
	uint32_t flags = local_irq_save();
	uint8_t cpu = allocator_cpu_index();
	if (allocator_lock_depth[cpu] != 0) {
		++allocator_lock_depth[cpu];
		return flags;
	}
	spin_lock(&allocator_lock);
	allocator_lock_depth[cpu] = 1;
	return flags;
}

void allocator_lock_release(uint32_t flags)
{
	uint8_t cpu = allocator_cpu_index();
	if (allocator_lock_depth[cpu] == 0) {
		local_irq_restore(flags);
		return;
	}
	if (--allocator_lock_depth[cpu] == 0)
		spin_unlock(&allocator_lock);
	local_irq_restore(flags);
}

// Map physical pages for a newly allocated tag and initialize its phy chain.
// Assumes alloc_size is page-aligned and tag has no existing mappings.
static void gpa_map_tag_pages(malloc_tag_t *tag, size_t alloc_size, size_t used_size)
{
	/*
	 * Expect alloc_size to be page aligned and tag to be freshly allocated.
	 * used_size represents the logical consumption within the mapped region.
	 */
	struct vmm_entry *vir_mem = vmm_alloc(alloc_size, VMM_ENTRY_PRESENT_BIT | VMM_ENTRY_READ_WRITE_BIT);

	mem_set_ptr_tag(tag, vir_mem->ptr);
	mem_set_size_tag(tag, vir_mem->size);
	mem_set_used_tag(tag, used_size);
	mem_set_vmm_tag(tag, vir_mem);
	struct list_head *tag_chain = mem_get_chain_tag(tag);

	for (void *vir_ptr = mem_get_ptr_tag(tag); vir_ptr < mem_get_ptr_tag(tag) + mem_get_size_tag(tag); vir_ptr += PAGE_SIZE) {
		fatptr_t phy_mem = phy_mem_alloc(PAGE_SIZE, PHY_MEM_ALLOC_HIGH);
		struct vmm_entry vir_info = {
			.ptr = vir_ptr,
			.size = PAGE_SIZE,
			.flags = vir_mem->flags,
		};
		RESET_LIST_ITEM(&vir_info.list);

		map_pages(&phy_mem, &vir_info);
		memset(vir_info.ptr, 0, vir_info.size);

		phy_mem_tag_t *phy_tag = mem_get_phy_mem_tag();
		mem_set_fatptr_phy_mem(phy_tag, phy_mem);
		mem_set_refcnt_phy_mem(phy_tag, 1);

		mem_insert_phy_mem_tag(phy_tag, tag_chain, false);
	}
}

// Allocate and map a fresh region for the requested size.
// Assumes req is a non-zero allocation size.
static void gpa_alloc_new_region(malloc_tag_t *tag, size_t req)
{
	size_t req_align = round_up_to_page(req);

	gpa_map_tag_pages(tag, req_align, req);
}

// Split an existing tag region to satisfy a new allocation.
// Assumes tag has enough free space for req.
static malloc_tag_t *gpa_split_tag_region(malloc_tag_t *tag, size_t req)
{
	/* Reserve the source tail while obtaining metadata, which may grow the
	 * malloc-tag slab and recursively allocate from the GPA allocator. */
	size_t original_used = mem_get_used_tag(tag);
	mem_set_used_tag(tag, mem_get_size_tag(tag));
	malloc_tag_t *mem = mem_get_tag();
	mem_set_used_tag(tag, original_used);
	if (mem == nullptr)
		return nullptr;
	void *mem_ptr = mem_get_ptr_tag(tag) + original_used;
	size_t tag_free = mem_get_size_tag(tag) - original_used;

	struct list_head *tag_chain = mem_get_chain_tag(tag);

	mem_set_ptr_tag(mem, mem_ptr);
	mem_set_size_tag(mem, tag_free);
	mem_set_used_tag(mem, req);
	mem_set_vmm_tag(mem, mem_get_vmm_tag(tag));
	struct list_head *mem_chain = mem_get_chain_tag(mem);

	size_t len_acc = 0;
	list_for_each(tag_chain) {
		phy_mem_tag_t *cur = mem_get_phy_tag_from_link(it);
		fatptr_t cur_phy = mem_get_fatptr_phy_mem(cur);

		size_t mem_s = (size_t)mem_get_ptr_tag(mem);
		size_t mem_e = (size_t)mem_get_ptr_tag(mem) + mem_get_size_tag(mem);

		size_t tag_s = (size_t)mem_get_ptr_tag(tag) + len_acc;
		size_t tag_e = (size_t)tag_s + cur_phy.len;

		if ((tag_s <= mem_e) && (mem_s <= tag_e)) {
			mem_set_refcnt_phy_mem(cur, mem_get_refcnt_phy_mem(cur) + 1);
			mem_insert_phy_mem_tag(cur, mem_chain, false);
		}

		len_acc += cur_phy.len;
	}

	mem_set_size_tag(tag, mem_get_used_tag(tag));

	return mem;
}

// Initialize a GPA allocation tracking page.
// Assumes mem is a fresh tag and PAGE_SIZE is the tracking page size.
static void gpa_init_alloc_table(malloc_tag_t *mem)
{
	gpa_map_tag_pages(mem, PAGE_SIZE, PAGE_SIZE);
}

// Record an allocation in the chained allocation table.
// Assumes loc points at the head tracking page.
static void gpa_record_alloc(malloc_tag_t *ptr, const malloc_tag_t *loc)
{
	const size_t num_elm = PAGE_SIZE / sizeof(malloc_tag_t *);
	const size_t next_idx = num_elm - 1;
	const malloc_tag_t *current = loc;

	while (current != nullptr) {
		malloc_tag_t **array_ptr = mem_get_ptr_tag(current);

		for (size_t i = 0; i < next_idx; i++) {
			if (array_ptr[i] == nullptr) {
				array_ptr[i] = ptr;
				return;
			}
		}

		malloc_tag_t *next_page = array_ptr[next_idx];
		if (next_page == nullptr) {
			next_page = mem_get_tag();
			gpa_init_alloc_table(next_page);
			mem_register_tag(next_page);
			array_ptr[next_idx] = next_page;
		}

		current = next_page;
	}
}

// Lookup an allocation entry for a given virtual pointer.
// Assumes loc points at the head tracking page.
static malloc_tag_t **gpa_lookup_alloc(void *ptr, const malloc_tag_t *loc)
{
	const size_t num_elm = PAGE_SIZE / sizeof(malloc_tag_t *);
	const size_t next_idx = num_elm - 1;
	const malloc_tag_t *current = loc;

	while (current != nullptr) {
		malloc_tag_t **array_ptr = mem_get_ptr_tag(current);

		for (size_t i = 0; i < next_idx; i++) {
			if (array_ptr[i] != nullptr && mem_get_ptr_tag(array_ptr[i]) == ptr)
				return &array_ptr[i];
		}

		current = array_ptr[next_idx];
	}

	return nullptr;
}

fatptr_t mem_gpa_alloc(size_t req)
{
	uint32_t flags = allocator_lock_acquire();
	size_t allocation_size = req;
#ifdef JANOS_DEBUG_STACK
	if (req > SIZE_MAX - DEBUG_REDZONE_SIZE) {
		allocator_lock_release(flags);
		return (fatptr_t){ .ptr = nullptr, .len = 0 };
	}
	allocation_size += DEBUG_REDZONE_SIZE;
#endif
	if (!gpa_initialized) {
		gpa_initialized = true;
		gpa_allocs = mem_get_tag();
		gpa_init_alloc_table(gpa_allocs);
		mem_register_tag(gpa_allocs);
	}

	malloc_tag_t *mem = mem_find_best_fit(allocation_size);

	if (mem == nullptr) {
		mem = mem_get_tag();
		if (mem == nullptr) {
			allocator_lock_release(flags);
			return (fatptr_t){ .ptr = nullptr, .len = 0 };
		}
		gpa_alloc_new_region(mem, allocation_size);
		mem_register_tag(mem);
	} else {
		mem = gpa_split_tag_region(mem, allocation_size);
		if (mem == nullptr) {
			allocator_lock_release(flags);
			return (fatptr_t){ .ptr = nullptr, .len = 0 };
		}
		mem_register_tag(mem);
	}

	gpa_record_alloc(mem, gpa_allocs);

#ifdef DEBUG
	mem_debug_lists();
#endif

	fatptr_t result = (fatptr_t){
		.ptr = mem_get_ptr_tag(mem),
		.len = req,
	};
#ifdef JANOS_DEBUG_STACK
	debug_redzone_fill(result.ptr, result.len);
	struct debug_allocation *record = debug_allocation_add(result.ptr, result.len,
		(uintptr_t)__builtin_return_address(0));
	if (record != nullptr)
		debug_allocation_emit_alloc(record);
	else
		trace_emit(TRACE_ALLOC_REJECT, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			(uint32_t)(uintptr_t)result.ptr, (uint32_t)result.len, 1, 1, 0, 0);
#endif
	allocator_lock_release(flags);
	return result;
}

static void gpa_release(malloc_tag_t **tag_entry)
{
	if (tag_entry == nullptr || *tag_entry == nullptr)
		return;
	malloc_tag_t *tag = *tag_entry;
	*tag_entry = nullptr;
	malloc_tag_t *tag_to_free = mem_coalesce_tag(tag);
	void *tag_ptr = mem_get_ptr_tag(tag_to_free);

	struct list_head *chain = mem_get_chain_tag(tag_to_free);

	list_for_each(chain) {
		phy_mem_tag_t *phy_tag = mem_get_phy_tag_from_link(it);
		fatptr_t fatptr = mem_get_fatptr_phy_mem(phy_tag);
		switch (mem_get_refcnt_phy_mem(phy_tag)) {
		case 0:
			BUG("phy_mem_tag with a zero refcnt\n");
			break;
		case 1: {
			mprint("gpa freeing phy mem [ptr: %x, len: %x]\n", fatptr.ptr, fatptr.len);
			struct vmm_entry vir_mem = {
				.ptr = (void *)((size_t)tag_ptr & 0xfffff000),
				.size = fatptr.len,
				.flags = 0,
			};
			RESET_LIST_ITEM(&vir_mem.list);

			map_pages(&fatptr, &vir_mem);

			phy_mem_free(fatptr);
			break;
		}
		default:
			mprint("gpa not freeing phy mem [ptr: %x, len: %x]\n", fatptr.ptr, fatptr.len);
			break;
		}
		tag_ptr += fatptr.len;
	}
	bool same_size = mem_get_vmm_tag(tag_to_free)->size == mem_get_size_tag(tag_to_free);
	bool same_ptr = mem_get_vmm_tag(tag_to_free)->ptr == mem_get_ptr_tag(tag_to_free);

	if (same_size && same_ptr) {
		vmm_free(mem_get_vmm_tag(tag_to_free)->ptr);
	}

	mem_unregister_tag(tag_to_free);
#ifdef DEBUG
	mem_debug_lists();
#endif
}

void mem_gpa_free(fatptr_t freeing)
{
	uint32_t flags = allocator_lock_acquire();
	malloc_tag_t **tag_entry = gpa_lookup_alloc(freeing.ptr, gpa_allocs);
	if (tag_entry == nullptr || *tag_entry == nullptr) {
#ifdef JANOS_DEBUG_STACK
		struct debug_allocation *record = debug_allocation_find(freeing.ptr);
		trace_emit(record != nullptr && record->freed ? TRACE_DOUBLE_FREE :
			TRACE_ALLOC_REJECT, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			(uint32_t)(uintptr_t)freeing.ptr, (uint32_t)freeing.len,
			record == nullptr ? 0 : record->id,
			record == nullptr ? 0 : (uint32_t)record->free_pc, 0, 0);
#endif
		allocator_lock_release(flags);
		return;
	}
#ifdef JANOS_DEBUG_STACK
	struct debug_allocation *record = debug_allocation_find(freeing.ptr);
	if (record != nullptr && record->freed) {
		trace_emit(TRACE_DOUBLE_FREE, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			record->id, (uint32_t)(uintptr_t)freeing.ptr,
			(uint32_t)record->free_pc,
			(uint32_t)(uintptr_t)__builtin_return_address(0), 0, 0);
		allocator_lock_release(flags);
		return;
	}
	if (record != nullptr) {
		size_t bad_offset = debug_redzone_bad_offset(record);
		if (bad_offset != SIZE_MAX)
			trace_emit(TRACE_REDZONE_FAILURE, TRACE_FLAG_ERROR,
				(struct trace_context){ 0 }, record->id,
				(uint32_t)(uintptr_t)freeing.ptr, (uint32_t)bad_offset,
				(uint32_t)record->size,
				(uint32_t)(uintptr_t)__builtin_return_address(0), 0);
		debug_poison(record->address, record->size);
		record->freed = true;
		record->free_pc = (uintptr_t)__builtin_return_address(0);
		trace_emit(TRACE_FREE, TRACE_FLAG_NONE, (struct trace_context){ 0 },
			record->id, (uint32_t)(uintptr_t)freeing.ptr,
			(uint32_t)record->size, record->owner_pid,
			(uint32_t)record->free_pc, 1);
		void *evicted_address;
		size_t evicted_size;
		(void)debug_quarantine_add(record->address, record->id, record->size,
			&evicted_address, &evicted_size);
		if (evicted_address != nullptr) {
			malloc_tag_t **evicted_entry = gpa_lookup_alloc(evicted_address,
				gpa_allocs);
			gpa_release(evicted_entry);
		}
		trace_emit(TRACE_QUARANTINE, TRACE_FLAG_NONE, (struct trace_context){ 0 },
			record->id, (uint32_t)record->size,
			(uint32_t)debug_quarantine_count, evicted_address != nullptr,
			(uint32_t)(uintptr_t)record->address, 0);
		allocator_lock_release(flags);
		return;
	}
#endif
	gpa_release(tag_entry);
	allocator_lock_release(flags);
}

allocator_t get_gpa_allocator()
{
	return (allocator_t){ .alloc = mem_gpa_alloc, .free = mem_gpa_free };
}
