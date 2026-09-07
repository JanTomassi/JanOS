#include <kernel/allocator.h>
#include <kernel/display.h>
#include <kernel/mem_allocs.h>
#include <kernel/phy_mem.h>
#include <kernel/trace.h>
#include <kernel/vir_mem.h>

#include <list.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

MODULE("Slab Allocator");

typedef mem_malloc_tag_t malloc_tag_t;
typedef mem_phy_mem_tag_t phy_mem_tag_t;

fatptr_t mem_gpa_alloc(size_t req);
void mem_gpa_free(fatptr_t freeing);

struct slab_object {
	struct slab_object *next;
};

struct slab {
	void *mem;
	size_t len;
	size_t in_use;
	size_t capacity;
	struct slab_object *free_list;
	malloc_tag_t *tag;
	struct list_head list;
	struct list_head *list_owner;
	struct slab_cache *cache;
};

struct slab_cache {
	const char *name;
	size_t obj_size;
	size_t requested_size;
	size_t redzone_size;
	size_t align;
	size_t objs_per_slab;
	size_t free_objs;
	size_t reserve_free;
	slab_ctor_t ctor;
	slab_dtor_t dtor;
	bool release_empty;

	struct list_head partial;
	struct list_head full;
	struct list_head empty;
	struct list_head list;
};

static struct list_head slab_caches = { .next = &slab_caches, .prev = &slab_caches };
static bool slab_initialized = false;
static bool tag_caches_ready = false;

static slab_cache_t malloc_tag_cache = { 0 };
static slab_cache_t phy_mem_tag_cache = { 0 };
static slab_cache_t phy_mem_link_cache = { 0 };

static struct slab malloc_tag_slab = { 0 };
static struct slab phy_mem_tag_slab = { 0 };
static struct slab phy_mem_link_slab = { 0 };

static void slab_release_object(slab_cache_t *cache, struct slab *slab,
	void *address);
static void slab_return_obj(struct slab *slab, void *ptr);

/* Keep slab membership explicit so released slabs cannot be moved via stale
 * list links. */
static void slab_list_add(struct slab *slab, struct list_head *head)
{
	if (slab == nullptr || head == nullptr)
		return;
	if (slab->list_owner != nullptr)
		list_rm(&slab->list);
	else
		RESET_LIST_ITEM(&slab->list);
	list_add(&slab->list, head);
	slab->list_owner = head;
}

static void slab_list_move(struct slab *slab, struct list_head *head)
{
	if (slab == nullptr || head == nullptr || slab->list_owner == head)
		return;
	if (slab->list_owner != nullptr)
		list_rm(&slab->list);
	else
		RESET_LIST_ITEM(&slab->list);
	list_add(&slab->list, head);
	slab->list_owner = head;
}

static void slab_list_remove(struct slab *slab)
{
	if (slab == nullptr)
		return;
	if (slab->list_owner != nullptr)
		list_rm(&slab->list);
	RESET_LIST_ITEM(&slab->list);
	slab->list_owner = nullptr;
}

#ifdef JANOS_DEBUG_STACK
#define SLAB_DEBUG_ALLOCATION_LIMIT 2048u
#define SLAB_DEBUG_REDZONE_SIZE 16u
#define SLAB_DEBUG_REDZONE_BYTE 0xd3u

struct slab_debug_allocation {
	bool used;
	bool freed;
	uint32_t id;
	void *address;
	size_t size;
	uintptr_t allocate_pc;
	uintptr_t free_pc;
};

static struct slab_debug_allocation slab_debug_allocations[SLAB_DEBUG_ALLOCATION_LIMIT];

static struct slab_debug_allocation *slab_debug_find(void *address)
{
	for (size_t i = 0; i < SLAB_DEBUG_ALLOCATION_LIMIT; ++i)
		if (slab_debug_allocations[i].used && slab_debug_allocations[i].address == address)
			return &slab_debug_allocations[i];
	return nullptr;
}

static struct slab_debug_allocation *slab_debug_add(void *address, size_t size,
	uintptr_t allocate_pc)
{
	struct slab_debug_allocation *record = slab_debug_find(address);
	if (record != nullptr && !record->freed)
		return nullptr;
	if (record == nullptr) {
		for (size_t i = 0; i < SLAB_DEBUG_ALLOCATION_LIMIT; ++i) {
			if (slab_debug_allocations[i].used && !slab_debug_allocations[i].freed)
				continue;
			record = &slab_debug_allocations[i];
			break;
		}
	}
	if (record == nullptr)
		return nullptr;
	*record = (struct slab_debug_allocation){
		.used = true,
		.id = trace_allocation_id(),
		.address = address,
		.size = size,
		.allocate_pc = allocate_pc,
	};
	return record;
}

static void slab_debug_emit_alloc(slab_cache_t *cache, void *address, size_t size)
{
	for (size_t i = 0; i < cache->redzone_size; ++i)
		((uint8_t *)address)[size + i] = SLAB_DEBUG_REDZONE_BYTE;
	struct slab_debug_allocation *record = slab_debug_add(address, size,
		(uintptr_t)__builtin_return_address(0));
	if (record == nullptr) {
		trace_emit(TRACE_ALLOC_REJECT, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			(uint32_t)(uintptr_t)address, (uint32_t)(uintptr_t)cache,
			(uint32_t)size, 1, 0, 0);
		return;
	}
	trace_emit(TRACE_ALLOC, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		record->id, (uint32_t)(uintptr_t)address, (uint32_t)size,
		(uint32_t)(uintptr_t)cache, (uint32_t)record->allocate_pc, 1);
}

static bool slab_debug_emit_free(slab_cache_t *cache, void *address, size_t size)
{
	struct slab_debug_allocation *record = slab_debug_find(address);
	if (record == nullptr) {
		trace_emit(TRACE_ALLOC_REJECT, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			(uint32_t)(uintptr_t)address, (uint32_t)(uintptr_t)cache,
			(uint32_t)size, 2, (uint32_t)(uintptr_t)__builtin_return_address(0), 0);
		return true;
	}
	if (record->freed) {
		trace_emit(TRACE_DOUBLE_FREE, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			record->id, (uint32_t)(uintptr_t)address,
			(uint32_t)record->free_pc,
			(uint32_t)(uintptr_t)__builtin_return_address(0), 0, 0);
		return false;
	}
	const uint8_t *redzone = (const uint8_t *)address + size;
	for (size_t i = 0; i < cache->redzone_size; ++i) {
		if (redzone[i] != SLAB_DEBUG_REDZONE_BYTE) {
			trace_emit(TRACE_REDZONE_FAILURE, TRACE_FLAG_ERROR,
				(struct trace_context){ 0 }, record->id,
				(uint32_t)(uintptr_t)address, (uint32_t)i,
				(uint32_t)size, (uint32_t)record->free_pc, 1);
			break;
		}
	}
	for (size_t i = 0; i < size; ++i)
		((uint8_t *)address)[i] = 0xa5u;
	record->freed = true;
	record->free_pc = (uintptr_t)__builtin_return_address(0);
	trace_emit(TRACE_FREE, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		record->id, (uint32_t)(uintptr_t)address, (uint32_t)size,
		(uint32_t)(uintptr_t)cache, (uint32_t)record->free_pc, 0);
	return true;
}

static bool slab_debug_is_freed(void *address)
{
	struct slab_debug_allocation *record = slab_debug_find(address);
	return record != nullptr && record->freed;
}

static void slab_debug_emit_reject(slab_cache_t *cache, void *address, size_t size,
	uint32_t reason)
{
	struct slab_debug_allocation *record = slab_debug_find(address);
	trace_emit(TRACE_ALLOC_REJECT, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
		(uint32_t)(uintptr_t)address, (uint32_t)(uintptr_t)cache,
		(uint32_t)size, reason, record == nullptr ? 0 : record->id, 0);
}

#define SLAB_DEBUG_QUARANTINE_LIMIT 64u

struct slab_debug_quarantine_entry {
	bool used;
	slab_cache_t *cache;
	struct slab *slab;
	void *address;
};

static struct slab_debug_quarantine_entry slab_debug_quarantine[
	SLAB_DEBUG_QUARANTINE_LIMIT];
static size_t slab_debug_quarantine_head;
static size_t slab_debug_quarantine_count;

static bool slab_debug_quarantine_add(slab_cache_t *cache, struct slab *slab,
	void *address, struct slab_debug_quarantine_entry *evicted)
{
	if (evicted != nullptr)
		*evicted = (struct slab_debug_quarantine_entry){ 0 };
	if (slab_debug_quarantine_count == SLAB_DEBUG_QUARANTINE_LIMIT) {
		if (evicted != nullptr)
			*evicted = slab_debug_quarantine[slab_debug_quarantine_head];
		slab_debug_quarantine[slab_debug_quarantine_head] =
			(struct slab_debug_quarantine_entry){ 0 };
		slab_debug_quarantine_head =
			(slab_debug_quarantine_head + 1) % SLAB_DEBUG_QUARANTINE_LIMIT;
		--slab_debug_quarantine_count;
	}
	size_t index = (slab_debug_quarantine_head + slab_debug_quarantine_count) %
		SLAB_DEBUG_QUARANTINE_LIMIT;
	slab_debug_quarantine[index] = (struct slab_debug_quarantine_entry){
		.used = true, .cache = cache, .slab = slab, .address = address,
	};
	++slab_debug_quarantine_count;
	return true;
}

static void slab_debug_quarantine_release(
	const struct slab_debug_quarantine_entry *entry)
{
	if (entry != nullptr && entry->used)
		slab_release_object(entry->cache, entry->slab, entry->address);
}

static void slab_debug_quarantine_remove_slab(struct slab *slab)
{
	if (slab == nullptr)
		return;
	for (size_t position = 0; position < slab_debug_quarantine_count;) {
		size_t index = (slab_debug_quarantine_head + position) %
			SLAB_DEBUG_QUARANTINE_LIMIT;
		if (slab_debug_quarantine[index].slab != slab) {
			++position;
			continue;
		}
		for (size_t next = position; next + 1 < slab_debug_quarantine_count; ++next) {
			size_t from = (slab_debug_quarantine_head + next + 1) %
				SLAB_DEBUG_QUARANTINE_LIMIT;
			size_t to = (slab_debug_quarantine_head + next) %
				SLAB_DEBUG_QUARANTINE_LIMIT;
			slab_debug_quarantine[to] = slab_debug_quarantine[from];
		}
		size_t last = (slab_debug_quarantine_head +
			slab_debug_quarantine_count - 1) % SLAB_DEBUG_QUARANTINE_LIMIT;
		slab_debug_quarantine[last] =
			(struct slab_debug_quarantine_entry){ 0 };
		--slab_debug_quarantine_count;
	}
}
#endif

void slab_set_cache_reserve(slab_cache_t *cache, size_t reserve_free);

static void *slab_take_cache_obj_no_grow(slab_cache_t *cache);
static void slab_free_pages(malloc_tag_t *tag);
static void slab_init_bootstrap_cache(slab_cache_t *cache, struct slab *slab, const char *name, size_t obj_size, size_t align,
				      void *buffer, size_t obj_count, bool release_empty);

static size_t align_up(size_t val, size_t align)
{
	return (val + (align - 1)) & ~(align - 1);
}

static malloc_tag_t *slab_alloc_pages(size_t req)
{
	malloc_tag_t *tag = slab_take_cache_obj_no_grow(&malloc_tag_cache);
	if (tag == nullptr)
		BUG("malloc tag reserve exhausted");
	if (tag == nullptr)
		return nullptr;

	size_t req_align = round_up_to_page(req);
	struct vmm_entry *vir_mem = vmm_alloc(req_align, VMM_ENTRY_PRESENT_BIT | VMM_ENTRY_READ_WRITE_BIT);
	if (vir_mem == nullptr)
		goto fail_tag;

	mem_set_ptr_tag(tag, vir_mem->ptr);
	mem_set_size_tag(tag, vir_mem->size);
	mem_set_used_tag(tag, req_align);
	mem_set_vmm_tag(tag, vir_mem);
	struct list_head *tag_chain = mem_get_chain_tag(tag);
        RESET_LIST_ITEM(tag_chain);

	mem_register_tag(tag);

	for (void *vir_ptr = mem_get_ptr_tag(tag); vir_ptr < mem_get_ptr_tag(tag) + mem_get_size_tag(tag); vir_ptr += PAGE_SIZE) {
		fatptr_t phy_mem = phy_mem_alloc(PAGE_SIZE, PHY_MEM_ALLOC_HIGH);
		if (phy_mem.ptr == nullptr)
			goto fail_mem;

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

	return tag;
fail_mem:
	slab_free_pages(tag);
	return nullptr;
fail_tag:
	mem_give_tag(tag);
	return nullptr;
}

static void slab_free_pages(malloc_tag_t *tag)
{
	if (tag == nullptr)
		return;

	void *tag_ptr = mem_get_ptr_tag(tag);
	struct list_head *chain = mem_get_chain_tag(tag);

	list_for_each(chain) {
		phy_mem_tag_t *phy_tag = mem_get_phy_tag_from_link(it);
		fatptr_t fatptr = mem_get_fatptr_phy_mem(phy_tag);
		switch (mem_get_refcnt_phy_mem(phy_tag)) {
		case 0:
			BUG("phy_mem_tag with a zero refcnt\n");
			break;
		case 1: {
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
			break;
		}
		tag_ptr += fatptr.len;
	}

	bool same_size = mem_get_vmm_tag(tag)->size == mem_get_size_tag(tag);
	bool same_ptr = mem_get_vmm_tag(tag)->ptr == mem_get_ptr_tag(tag);

	if (same_size && same_ptr) {
		vmm_free(mem_get_vmm_tag(tag)->ptr);
	}

	mem_unregister_tag(tag);
}

static struct slab *slab_new_slab(slab_cache_t *cache)
{
	if (cache == nullptr)
		return nullptr;

	malloc_tag_t *tag = slab_alloc_pages(PAGE_SIZE);
	if (tag == nullptr)
		return nullptr;

	struct slab *slab = mem_gpa_alloc(sizeof(*slab)).ptr;
	if (slab == nullptr) {
		slab_free_pages(tag);
		return nullptr;
	}

	slab->mem = mem_get_ptr_tag(tag);
	slab->len = mem_get_size_tag(tag);
	slab->tag = tag;
	slab->in_use = 0;
	slab->capacity = cache->objs_per_slab;
	slab->cache = cache;
	slab->list_owner = nullptr;
	RESET_LIST_ITEM(&slab->list);

	slab->free_list = nullptr;

	uint8_t *walker = slab->mem;
	for (size_t i = 0; i < cache->objs_per_slab; i++) {
		struct slab_object *obj = (struct slab_object *)(walker + (i * cache->obj_size));
		obj->next = slab->free_list;
		slab->free_list = obj;
	}

	cache->free_objs += cache->objs_per_slab;
	slab_list_add(slab, &cache->empty);
	return slab;
}

static void slab_release_slab(struct slab *slab)
{
	if (slab == nullptr)
		return;

	if (slab->tag == nullptr) {
		slab_list_remove(slab);
		return;
	}

	slab_list_remove(slab);
#ifdef JANOS_DEBUG_STACK
	slab_debug_quarantine_remove_slab(slab);
#endif
	malloc_tag_t *tag = slab->tag;
	slab->tag = nullptr;
	slab->cache = nullptr;
	slab->mem = nullptr;
	slab->len = 0;
	slab->in_use = 0;
	slab->capacity = 0;
	slab->free_list = nullptr;
	slab_free_pages(tag);
	mem_gpa_free((fatptr_t){ .ptr = slab, .len = sizeof(*slab) });
}

static void slab_release_object(slab_cache_t *cache, struct slab *slab,
	void *address)
{
	if (cache == nullptr || slab == nullptr || address == nullptr ||
		slab->cache != cache || slab->in_use == 0)
		return;
	slab_return_obj(slab, address);
	++cache->free_objs;
	if (slab->in_use == 0) {
		slab_list_move(slab, &cache->empty);
		if (cache->release_empty && cache->free_objs >= slab->capacity &&
			cache->free_objs - slab->capacity >= cache->reserve_free) {
			cache->free_objs -= slab->capacity;
			slab_release_slab(slab);
		}
		return;
	}
	if (slab->list_owner == &cache->full)
		slab_list_move(slab, &cache->partial);
}

static struct slab *slab_find_for_ptr(slab_cache_t *cache, void *ptr)
{
	list_for_each(&cache->partial) {
		struct slab *slab = list_entry(it, struct slab, list);
		uint8_t *base = slab->mem;
		if ((uint8_t *)ptr >= base && (uint8_t *)ptr < base + slab->len)
			return slab;
	}
	list_for_each(&cache->full) {
		struct slab *slab = list_entry(it, struct slab, list);
		uint8_t *base = slab->mem;
		if ((uint8_t *)ptr >= base && (uint8_t *)ptr < base + slab->len)
			return slab;
	}
	list_for_each(&cache->empty) {
		struct slab *slab = list_entry(it, struct slab, list);
		uint8_t *base = slab->mem;
		if ((uint8_t *)ptr >= base && (uint8_t *)ptr < base + slab->len)
			return slab;
	}
	return nullptr;
}

static bool slab_in_free_list(const struct slab *slab, const void *ptr)
{
	for (const struct slab_object *it = slab->free_list; it != nullptr; it = it->next) {
		if (it == ptr)
			return true;
	}
	return false;
}

static void *slab_take_obj(struct slab *slab)
{
	if (slab->free_list == nullptr)
		return nullptr;

	struct slab_object *obj = slab->free_list;
	slab->free_list = obj->next;
	slab->in_use += 1;
	return obj;
}

static void slab_return_obj(struct slab *slab, void *ptr)
{
	struct slab_object *node = ptr;
	node->next = slab->free_list;
	slab->free_list = node;
	slab->in_use -= 1;
}

static void *slab_take_cache_obj_no_grow(slab_cache_t *cache)
{
	if (cache == nullptr)
		return nullptr;

	struct slab *target = nullptr;

	if (cache->partial.next != &cache->partial)
		target = list_entry(cache->partial.next, struct slab, list);
	else if (cache->empty.next != &cache->empty)
		target = list_entry(cache->empty.next, struct slab, list);
	else
		return nullptr;

	void *obj = slab_take_obj(target);
	if (obj == nullptr)
		return nullptr;

	cache->free_objs -= 1;
	if (cache->ctor != nullptr)
		cache->ctor(obj);
	else
		memset(obj, 0, cache->obj_size);

	if (target->in_use == target->capacity)
		slab_list_move(target, &cache->full);
	else if (target->list_owner == &cache->empty)
		slab_list_move(target, &cache->partial);

#ifdef JANOS_DEBUG_STACK
	slab_debug_emit_alloc(cache, obj, cache->requested_size);
#endif

	return obj;
}

static slab_cache_t *slab_find_or_create_cache(size_t size)
{
	list_for_each(&slab_caches) {
		slab_cache_t *cache = list_entry(it, slab_cache_t, list);
		if (cache->requested_size == size)
			return cache;
	}

	return slab_create("general", size, sizeof(void *), nullptr, nullptr);
}

static void ensure_initialized(void)
{
	if (slab_initialized)
		return;

	slab_initialized = true;
}

slab_cache_t *slab_create(const char *name, size_t obj_size, size_t align, slab_ctor_t ctor, slab_dtor_t dtor)
{
	uint32_t lock_flags = allocator_lock_acquire();
	if (obj_size == 0)
	{
		allocator_lock_release(lock_flags);
		return nullptr;
	}

	size_t real_align = align == 0 ? sizeof(void *) : align;
	if (real_align < sizeof(void *))
		real_align = sizeof(void *);

	size_t requested_size = align_up(obj_size, real_align);
	if (requested_size < sizeof(struct slab_object))
		requested_size = sizeof(struct slab_object);
	size_t storage_size = requested_size;
#ifdef JANOS_DEBUG_STACK
	if (storage_size > SIZE_MAX - SLAB_DEBUG_REDZONE_SIZE) {
		allocator_lock_release(lock_flags);
		return nullptr;
	}
	storage_size += SLAB_DEBUG_REDZONE_SIZE;
#endif
	size_t aligned_size = align_up(storage_size, real_align);
	if (aligned_size < sizeof(struct slab_object))
		aligned_size = sizeof(struct slab_object);

	size_t objs_per_slab = PAGE_SIZE / aligned_size;
	if (objs_per_slab == 0) {
		allocator_lock_release(lock_flags);
		return nullptr;
	}

	slab_cache_t *cache = mem_gpa_alloc(sizeof(*cache)).ptr;
	if (cache == nullptr) {
		allocator_lock_release(lock_flags);
		return nullptr;
	}

	cache->name = name;
	cache->obj_size = aligned_size;
	cache->requested_size = requested_size;
#ifdef JANOS_DEBUG_STACK
	cache->redzone_size = aligned_size - requested_size;
#else
	cache->redzone_size = 0;
#endif
	cache->align = real_align;
	cache->objs_per_slab = objs_per_slab;
	cache->free_objs = 0;
	cache->reserve_free = 0;
	cache->ctor = ctor;
	cache->dtor = dtor;
	cache->release_empty = true;

	RESET_LIST_ITEM(&cache->partial);
	RESET_LIST_ITEM(&cache->full);
	RESET_LIST_ITEM(&cache->empty);
	RESET_LIST_ITEM(&cache->list);

	list_add(&cache->list, slab_caches.prev);
	allocator_lock_release(lock_flags);
	return cache;
}

fatptr_t slab_alloc_obj(slab_cache_t *cache)
{
	if (cache == nullptr) {
		BUG("cache must not be nullptr");
	}

	if (!slab_initialized)
		ensure_initialized();
	uint32_t lock_flags = allocator_lock_acquire();

	struct slab *target = nullptr;

	if (cache->reserve_free > 0 && cache->free_objs <= cache->reserve_free) {
		size_t save_reserve_free = cache->reserve_free;
		cache->reserve_free = 0;

		target = slab_new_slab(cache);
		if (target == nullptr)
		{
			allocator_lock_release(lock_flags);
			return (fatptr_t){ .ptr = nullptr, .len = 0 };
		}

		cache->reserve_free = save_reserve_free;
	}

	if (target == nullptr && cache->partial.next != &cache->partial)
		target = list_entry(cache->partial.next, struct slab, list);
	else if (target == nullptr && cache->empty.next != &cache->empty)
		target = list_entry(cache->empty.next, struct slab, list);

	if (target == nullptr)
		target = slab_new_slab(cache);

	if (target == nullptr) {
		allocator_lock_release(lock_flags);
		return (fatptr_t){ .ptr = nullptr, .len = 0 };
	}

	void *obj = slab_take_obj(target);
	if (obj == nullptr) {
		allocator_lock_release(lock_flags);
		return (fatptr_t){ .ptr = nullptr, .len = 0 };
	}

	cache->free_objs -= 1;
	if (cache->ctor != nullptr)
		cache->ctor(obj);
	else
		memset(obj, 0, cache->obj_size);

	if (target->in_use == target->capacity)
		slab_list_move(target, &cache->full);
	else if (target->list_owner == &cache->empty)
		slab_list_move(target, &cache->partial);

#ifdef JANOS_DEBUG_STACK
	slab_debug_emit_alloc(cache, obj, cache->requested_size);
#endif

	fatptr_t result = (fatptr_t){ .ptr = obj, .len = cache->requested_size };
	allocator_lock_release(lock_flags);
	return result;
}

bool slab_free_obj(slab_cache_t *cache, fatptr_t obj)
{
	if (cache == nullptr || obj.ptr == nullptr)
		return false;
	uint32_t lock_flags = allocator_lock_acquire();

#ifdef JANOS_DEBUG_STACK
	if (obj.len != cache->requested_size) {
		slab_debug_emit_reject(cache, obj.ptr, obj.len, 5);
		allocator_lock_release(lock_flags);
		return false;
	}
#endif

	struct slab *slab = slab_find_for_ptr(cache, obj.ptr);
	if (slab == nullptr) {
		mprint("slab: cross-cache free rejected (%x)\n", obj.ptr);
#ifdef JANOS_DEBUG_STACK
		slab_debug_emit_reject(cache, obj.ptr, obj.len, 4);
#endif
		allocator_lock_release(lock_flags);
		return false;
	}

	const size_t offset = (size_t)((uint8_t *)obj.ptr - (uint8_t *)slab->mem);
	if (offset % cache->obj_size != 0 ||
		offset >= cache->obj_size * slab->capacity) {
		mprint("slab: unaligned free (%x)\n", obj.ptr);
#ifdef JANOS_DEBUG_STACK
		trace_emit(TRACE_ALLOC_REJECT, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
			(uint32_t)(uintptr_t)obj.ptr, (uint32_t)(uintptr_t)cache,
			(uint32_t)obj.len, 3, (uint32_t)(uintptr_t)__builtin_return_address(0), 0);
#endif
		allocator_lock_release(lock_flags);
		return false;
	}

	if (slab_in_free_list(slab, obj.ptr)) {
		mprint("slab: double free detected (%x)\n", obj.ptr);
#ifdef JANOS_DEBUG_STACK
		slab_debug_emit_free(cache, obj.ptr, obj.len);
#endif
		allocator_lock_release(lock_flags);
		return false;
	}
	#ifdef JANOS_DEBUG_STACK
	if (slab_debug_is_freed(obj.ptr)) {
		slab_debug_emit_free(cache, obj.ptr, obj.len);
		allocator_lock_release(lock_flags);
		return false;
	}
	#endif

	if (cache->dtor != nullptr)
		cache->dtor(obj.ptr);

#ifdef JANOS_DEBUG_STACK
	if (!slab_debug_emit_free(cache, obj.ptr, obj.len)) {
		allocator_lock_release(lock_flags);
		return false;
	}
	if (cache->redzone_size != 0) {
		struct slab_debug_quarantine_entry evicted;
		(void)slab_debug_quarantine_add(cache, slab, obj.ptr, &evicted);
		slab_debug_quarantine_release(&evicted);
		struct slab_debug_allocation *record = slab_debug_find(obj.ptr);
		trace_emit(TRACE_QUARANTINE, TRACE_FLAG_NONE, (struct trace_context){ 0 },
			record == nullptr ? 0 : record->id, (uint32_t)obj.len,
			(uint32_t)slab_debug_quarantine_count, evicted.used,
			(uint32_t)(uintptr_t)obj.ptr, (uint32_t)(uintptr_t)cache);
		allocator_lock_release(lock_flags);
		return true;
	}
#endif

	slab_release_object(cache, slab, obj.ptr);

	allocator_lock_release(lock_flags);
	return true;
}

void slab_destroy(slab_cache_t *cache)
{
	if (cache == nullptr)
		return;
	uint32_t lock_flags = allocator_lock_acquire();

	list_rm(&cache->list);

	while (cache->partial.next != &cache->partial) {
		struct slab *slab = list_entry(cache->partial.next, struct slab, list);
		slab_release_slab(slab);
	}
	while (cache->full.next != &cache->full) {
		struct slab *slab = list_entry(cache->full.next, struct slab, list);
		slab_release_slab(slab);
	}
	while (cache->empty.next != &cache->empty) {
		struct slab *slab = list_entry(cache->empty.next, struct slab, list);
		slab_release_slab(slab);
	}

	mem_gpa_free((fatptr_t){ .ptr = cache, .len = sizeof(*cache) });
	allocator_lock_release(lock_flags);
}

void init_slab_allocator(void)
{
	if (slab_initialized)
		return;

	ensure_initialized();
}

static void slab_init_bootstrap_cache(slab_cache_t *cache, struct slab *slab, const char *name, size_t obj_size, size_t align,
				      void *buffer, size_t obj_count, bool release_empty)
{
	size_t real_align = align == 0 ? sizeof(void *) : align;
	if (real_align < sizeof(void *))
		real_align = sizeof(void *);

	size_t aligned_size = align_up(obj_size, real_align);
	if (aligned_size < sizeof(struct slab_object))
		aligned_size = sizeof(struct slab_object);

	cache->name = name;
	cache->obj_size = aligned_size;
	cache->requested_size = aligned_size;
	cache->redzone_size = 0;
	cache->align = real_align;
	cache->objs_per_slab = obj_count;
	cache->free_objs = obj_count;
	cache->reserve_free = 0;
	cache->ctor = nullptr;
	cache->dtor = nullptr;
	cache->release_empty = release_empty;

	RESET_LIST_ITEM(&cache->partial);
	RESET_LIST_ITEM(&cache->full);
	RESET_LIST_ITEM(&cache->empty);
	RESET_LIST_ITEM(&cache->list);

	slab->mem = buffer;
	slab->len = aligned_size * obj_count;
	slab->in_use = 0;
	slab->capacity = obj_count;
	slab->free_list = nullptr;
	slab->tag = nullptr;
	slab->cache = cache;
	slab->list_owner = nullptr;
	RESET_LIST_ITEM(&slab->list);

	uint8_t *walker = slab->mem;
	for (size_t i = 0; i < obj_count; i++) {
		struct slab_object *obj = (struct slab_object *)(walker + (i * aligned_size));
		obj->next = slab->free_list;
		slab->free_list = obj;
	}

	slab_list_add(slab, &cache->empty);
}

void slab_init_tag_caches(mem_malloc_tag_t *malloc_tags, size_t malloc_tag_count, mem_phy_mem_tag_t *phy_tags, size_t phy_tag_count,
			  mem_phy_mem_link_t *phy_links, size_t phy_link_count)
{
	uint32_t lock_flags = allocator_lock_acquire();
	if (tag_caches_ready)
	{
		allocator_lock_release(lock_flags);
		return;
	}

	if (malloc_tags == nullptr || phy_tags == nullptr || phy_links == nullptr)
		BUG("tag slab buffers must not be null");

	if (malloc_tag_count == 0 || phy_tag_count == 0 || phy_link_count == 0)
		BUG("tag slab buffers must not be empty");

	slab_initialized = true;

	slab_init_bootstrap_cache(&malloc_tag_cache, &malloc_tag_slab, "malloc_tag", sizeof(malloc_tag_t), _Alignof(malloc_tag_t), malloc_tags,
				  malloc_tag_count, false);
	slab_init_bootstrap_cache(&phy_mem_tag_cache, &phy_mem_tag_slab, "phy_mem_tag", sizeof(phy_mem_tag_t), _Alignof(phy_mem_tag_t), phy_tags,
				  phy_tag_count, false);
	slab_init_bootstrap_cache(&phy_mem_link_cache, &phy_mem_link_slab, "phy_mem_link", sizeof(mem_phy_mem_link_t), _Alignof(mem_phy_mem_link_t),
				  phy_links, phy_link_count, false);

	slab_set_cache_reserve(&malloc_tag_cache, 10);
	slab_set_cache_reserve(&phy_mem_tag_cache, 10);
	slab_set_cache_reserve(&phy_mem_link_cache, 10);
	tag_caches_ready = true;
	allocator_lock_release(lock_flags);
}

void slab_set_cache_reserve(slab_cache_t *cache, size_t reserve_free)
{
	if (cache == nullptr)
		return;
	uint32_t lock_flags = allocator_lock_acquire();

	cache->reserve_free = reserve_free;
	while (cache->free_objs < cache->reserve_free) {
		struct slab *slab = slab_new_slab(cache);
		if (slab == nullptr)
			break;
	}
	if (cache->free_objs < cache->reserve_free)
		BUG("slab cache reserve unmet");
	allocator_lock_release(lock_flags);
}

slab_cache_t *slab_get_malloc_tag_cache(void)
{
	return tag_caches_ready ? &malloc_tag_cache : nullptr;
}

slab_cache_t *slab_get_phy_mem_tag_cache(void)
{
	return tag_caches_ready ? &phy_mem_tag_cache : nullptr;
}

slab_cache_t *slab_get_phy_mem_link_cache(void)
{
	return tag_caches_ready ? &phy_mem_link_cache : nullptr;
}

static void slab_accumulate_stats(slab_cache_t *cache,
                                  struct list_head *list,
                                  struct slab_stats *stats)
{
	list_for_each(list) {
		struct slab *slab = list_entry(it, struct slab, list);
		stats->slab_count++;
		stats->capacity_objects += slab->capacity;
		stats->in_use_objects += slab->in_use;
		stats->free_objects += slab->capacity - slab->in_use;
		stats->reserved_bytes += slab->len;
		stats->in_use_bytes += slab->in_use * cache->obj_size;
		stats->free_bytes += (slab->capacity - slab->in_use) * cache->obj_size;
		stats->metadata_bytes += sizeof(*slab);
	}
}

void slab_get_stats(struct slab_stats *stats)
{
	if (stats == nullptr)
		return;
	*stats = (struct slab_stats){ 0 };
	uint32_t lock_flags = allocator_lock_acquire();
	list_for_each(&slab_caches) {
		slab_cache_t *cache = list_entry(it, slab_cache_t, list);
		stats->cache_count++;
		stats->metadata_bytes += sizeof(*cache);
		slab_accumulate_stats(cache, &cache->partial, stats);
		slab_accumulate_stats(cache, &cache->full, stats);
		slab_accumulate_stats(cache, &cache->empty, stats);
	}
	allocator_lock_release(lock_flags);
}

static fatptr_t slab_general_alloc(size_t req)
{
	uint32_t lock_flags = allocator_lock_acquire();
	if (!slab_initialized)
		ensure_initialized();

	if (req == 0) {
		allocator_lock_release(lock_flags);
		return (fatptr_t){ .ptr = nullptr, .len = 0 };
	}

	if (req > PAGE_SIZE) {
		fatptr_t result = mem_gpa_alloc(req);
		allocator_lock_release(lock_flags);
		return result;
	}

	slab_cache_t *cache = slab_find_or_create_cache(align_up(req, sizeof(void *)));
	fatptr_t result = slab_alloc_obj(cache);
	allocator_lock_release(lock_flags);
	return result;
}

static void slab_general_free(fatptr_t fatptr)
{
	uint32_t lock_flags = allocator_lock_acquire();
	if (!slab_initialized)
		ensure_initialized();

	if (fatptr.ptr == nullptr || fatptr.len == 0) {
		allocator_lock_release(lock_flags);
		return;
	}

	if (fatptr.len > PAGE_SIZE) {
		mem_gpa_free(fatptr);
		allocator_lock_release(lock_flags);
		return;
	}

	slab_cache_t *cache = slab_find_or_create_cache(align_up(fatptr.len, sizeof(void *)));
	slab_free_obj(cache, fatptr);
	allocator_lock_release(lock_flags);
}

allocator_t get_slab_allocator(void)
{
	ensure_initialized();
	return (allocator_t){ .alloc = slab_general_alloc, .free = slab_general_free };
}
