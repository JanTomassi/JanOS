#include "arch.h"
#include "board.h"
#include "kernel.h"
#include "layout.h"
#include "memory.h"
#include "page.h"
#include "pmm.h"
#include "vmm.h"

#define ENTRIES (PAGE_SIZE / sizeof(uint64_t))
#define L1_SHIFT 30
#define L2_SHIFT 21
#define L3_SHIFT PAGE_SHIFT
#define PRIVATE_SLOT (VMM_DYNAMIC_BASE >> L1_SHIFT)
#define STACK_PAGE (VMM_USER_STACK_TOP - PAGE_SIZE)

#define DESC_BLOCK 1ul
#define DESC_TABLE 3ul
#define DESC_TYPE 3ul
#define DESC_PA 0x0000fffffffff000ul
#define ATTR_DEVICE (1ul << 2)
#define AP_USER (1ul << 6)
#define AP_RO (1ul << 7)
#define INNER_SHAREABLE (3ul << 8)
#define ACCESS_FLAG (1ul << 10)
#define NON_GLOBAL (1ul << 11)
#define PXN (1ul << 53)
#define UXN (1ul << 54)

extern char __text[], __user[], __rodata[], __data[], __stack_top[];

static struct vmm_space kernel_space;
static struct vmm_space *active_space;
static uint64_t pa_limit;

struct task_space {
	struct vmm_space vmm;
	uint64_t stack;
};
static struct task_space tasks[TASK_COUNT];

static unsigned table_index(uint64_t va, unsigned shift)
{
	return (va >> shift) & (ENTRIES - 1);
}

static uint64_t *child_table(uint64_t entry)
{
	return (uint64_t *)(uintptr_t)(entry & DESC_PA);
}

static uint64_t table_descriptor(const uint64_t *table)
{
	return (uintptr_t)table | DESC_TABLE;
}

static void release_page(uint64_t pa)
{
	if (!pmm_free(pa))
		panic("invalid VMM page release");
}

static uint64_t *allocate_table(void)
{
	uint64_t pa;
	if (!pmm_alloc(&pa))
		return NULL;
	if (!page_aligned(pa) || pa >= pa_limit)
		panic("invalid page-table physical address");
	return memset((void *)(uintptr_t)pa, 0, PAGE_SIZE);
}

static void release_tables(uint64_t *table, unsigned shift)
{
	if (shift != L3_SHIFT) {
		for (unsigned i = 0; i < ENTRIES; ++i) {
			if ((table[i] & DESC_TYPE) == DESC_TABLE)
				release_tables(child_table(table[i]), shift - 9);
		}
	}
	release_page((uintptr_t)table);
}

/* Shareable normal RAM makes the hardware walker coherent with EL1 stores. */
static void invalidate_translations(void)
{
	__asm__ volatile("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory");
}

static void select_space(struct vmm_space *space)
{
	if (space == active_space)
		return;
	/* All roots contain the same EL1 mappings used between TTBR0 and TLBI. */
	__asm__ volatile("dsb ishst; msr ttbr0_el1, %0; isb; tlbi vmalle1; dsb ish; isb"
			 :: "r"(space->root) : "memory");
	active_space = space;
}

bool vmm_create(struct vmm_space *space)
{
	if (!active_space || !space || space->root)
		return false;
	uint64_t *root = allocate_table();
	if (!root)
		return false;
	memcpy(root, kernel_space.root, PRIVATE_SLOT * sizeof(*root));
	space->root = root;
	return true;
}

bool vmm_destroy(struct vmm_space *space)
{
	if (!space || !space->root || space == active_space || space == &kernel_space)
		return false;
	uint64_t entry = space->root[PRIVATE_SLOT];
	if (entry)
		release_tables(child_table(entry), L2_SHIFT);
	release_page((uintptr_t)space->root);
	space->root = NULL;
	return true;
}

bool vmm_activate(struct vmm_space *space)
{
	if (!active_space)
		return false;
	if (!space)
		space = &kernel_space;
	if (!space->root)
		return false;
	select_space(space);
	return true;
}

static bool private_page(const struct vmm_space *space, uint64_t va)
{
	return space && space != &kernel_space && space->root &&
	       va >= VMM_DYNAMIC_BASE && va < VMM_DYNAMIC_END && page_aligned(va);
}

static bool allowed_mapping(uint64_t pa, unsigned flags)
{
	if (!page_aligned(pa) || pa >= pa_limit ||
	    (flags & ~(VMM_WRITE | VMM_USER | VMM_EXEC)))
		return false;
	if (pa >= (uintptr_t)__user && pa < (uintptr_t)__rodata)
		return !(flags & VMM_WRITE) &&
		       (!(flags & VMM_EXEC) || (flags & VMM_USER));
	return !(flags & VMM_EXEC) && pmm_allocated(pa);
}

static uint64_t leaf_attributes(unsigned flags)
{
	uint64_t attr = ACCESS_FLAG | PXN | UXN;
	attr |= flags & VMM_DEVICE ? ATTR_DEVICE : INNER_SHAREABLE;
	if (!(flags & VMM_WRITE))
		attr |= AP_RO;
	if (flags & VMM_USER)
		attr |= AP_USER;
	if (flags & VMM_EXEC)
		attr &= ~(flags & VMM_USER ? UXN : PXN);
	return attr;
}

bool vmm_map(struct vmm_space *space, uint64_t va, uint64_t pa, unsigned flags)
{
	if (!private_page(space, va) || !allowed_mapping(pa, flags))
		return false;

	uint64_t *l1 = &space->root[PRIVATE_SLOT];
	uint64_t *l2 = child_table(*l1);
	bool new_l2 = !l2;
	if (new_l2) {
		l2 = allocate_table();
		if (!l2)
			return false;
	}

	uint64_t *branch = &l2[table_index(va, L2_SHIFT)];
	uint64_t *l3 = child_table(*branch);
	if (l3) {
		if (l3[table_index(va, L3_SHIFT)])
			return false;
	} else {
		l3 = allocate_table();
		if (!l3) {
			if (new_l2)
				release_page((uintptr_t)l2);
			return false;
		}
	}
	l3[table_index(va, L3_SHIFT)] = pa | leaf_attributes(flags) | NON_GLOBAL | DESC_TABLE;

	/* Fully initialize detached child tables before publishing them. */
	if (!*branch) {
		__asm__ volatile("dsb ishst" ::: "memory");
		*branch = table_descriptor(l3);
	}
	if (new_l2) {
		__asm__ volatile("dsb ishst" ::: "memory");
		*l1 = table_descriptor(l2);
	}
	if (space == active_space)
		invalidate_translations();
	return true;
}

static bool empty_table(const uint64_t *table)
{
	for (unsigned i = 0; i < ENTRIES; ++i) {
		if (table[i])
			return false;
	}
	return true;
}

bool vmm_unmap(struct vmm_space *space, uint64_t va, uint64_t *pa)
{
	if (!private_page(space, va))
		return false;
	uint64_t *l1 = &space->root[PRIVATE_SLOT];
	uint64_t *l2 = child_table(*l1);
	if (!l2)
		return false;
	uint64_t *branch = &l2[table_index(va, L2_SHIFT)];
	uint64_t *l3 = child_table(*branch);
	if (!l3)
		return false;
	uint64_t *leaf = &l3[table_index(va, L3_SHIFT)];
	uint64_t old = *leaf;
	if (!old)
		return false;
	*leaf = 0;
	bool free_l3 = empty_table(l3);
	if (free_l3)
		*branch = 0;
	bool free_l2 = free_l3 && empty_table(l2);
	if (free_l2)
		*l1 = 0;
	if (space == active_space)
		invalidate_translations();
	if (free_l3)
		release_page((uintptr_t)l3);
	if (free_l2)
		release_page((uintptr_t)l2);
	if (pa)
		*pa = old & DESC_PA;
	return true;
}

bool vmm_protect(struct vmm_space *space, uint64_t va, unsigned flags)
{
	if (!private_page(space, va))
		return false;
	uint64_t *l2 = child_table(space->root[PRIVATE_SLOT]);
	if (!l2)
		return false;
	uint64_t *l3 = child_table(l2[table_index(va, L2_SHIFT)]);
	if (!l3)
		return false;
	uint64_t *entry = &l3[table_index(va, L3_SHIFT)];
	uint64_t pa = *entry & DESC_PA;
	if (!*entry || !allowed_mapping(pa, flags))
		return false;
	uint64_t replacement = pa | leaf_attributes(flags) | NON_GLOBAL | DESC_TABLE;
	if (*entry == replacement)
		return true;

	/* Break before make; clear cached permission and walk state. */
	if (space == active_space) {
		*entry = 0;
		invalidate_translations();
	}
	*entry = replacement;
	if (space == active_space)
		invalidate_translations();
	return true;
}

bool vmm_lookup(const struct vmm_space *space, uint64_t va, struct vmm_mapping *mapping)
{
	if (!space || !space->root || va >= VMM_DYNAMIC_END || !mapping)
		return false;
	const uint64_t *table = space->root;

	for (unsigned shift = L1_SHIFT; shift >= L3_SHIFT; shift -= 9) {
		uint64_t entry = table[table_index(va, shift)];
		uint64_t type = entry & DESC_TYPE;
		if (shift != L3_SHIFT && type == DESC_TABLE) {
			table = child_table(entry);
			continue;
		}
		if (type != (shift == L3_SHIFT ? DESC_TABLE : DESC_BLOCK))
			return false;
		bool user = entry & AP_USER;
		uint64_t offset_mask = (1ul << shift) - 1;
		*mapping = (struct vmm_mapping) {
			.physical = (entry & DESC_PA & ~offset_mask) | (va & offset_mask),
			.flags = (entry & AP_RO ? 0u : VMM_WRITE) |
				 (user ? VMM_USER : 0u) |
				 (entry & (user ? UXN : PXN) ? 0u : VMM_EXEC) |
				 (entry & ATTR_DEVICE ? VMM_DEVICE : 0u),
		};
		return true;
	}
	return false;
}

/* Kernel mappings are built before any walker can see the root. */
static bool identity_range(uint64_t start, uint64_t end, unsigned flags)
{
	while (start < end) {
		uint64_t *table = kernel_space.root;
		for (unsigned shift = L1_SHIFT; shift >= L3_SHIFT; shift -= 9) {
			uint64_t *entry = &table[table_index(start, shift)];
			uint64_t span = 1ul << shift;
			if (!(start & (span - 1)) && end - start >= span) {
				*entry = start | leaf_attributes(flags) |
					 (shift == L3_SHIFT ? DESC_TABLE : DESC_BLOCK);
				start += span;
				break;
			}
			if (!*entry) {
				uint64_t *child = allocate_table();
				if (!child)
					return false;
				*entry = table_descriptor(child);
			}
			table = child_table(*entry);
		}
	}
	return true;
}

static bool make_kernel_space(void)
{
	const uint64_t device = BOARD_DEVICE_BASE;
	const uint64_t device_end = device + (1ul << L1_SHIFT);
	uint64_t ram_start;
	uint64_t ram_end = page_down(board_ram_end);
	uint64_t text = (uintptr_t)__text, user = (uintptr_t)__user;
	uint64_t rodata = (uintptr_t)__rodata, data = (uintptr_t)__data;

	if (!page_up(board_ram_base, &ram_start) || ram_start >= ram_end ||
	    ram_end > VMM_DYNAMIC_BASE || ram_end > pa_limit ||
	    device_end > VMM_DYNAMIC_BASE || device_end > pa_limit ||
	    (device < ram_end && ram_start < device_end))
		panic("unsupported VMM RAM/device layout");
	if (ram_start > text || text >= user || user >= rodata || rodata > data ||
	    data > (uintptr_t)__stack_top || (uintptr_t)__stack_top > ram_end ||
	    !page_aligned(text) || !page_aligned(user) ||
	    !page_aligned(rodata) || !page_aligned(data))
		panic("invalid VMM kernel image layout");

	kernel_space.root = allocate_table();
	if (!kernel_space.root)
		return false;
	if (identity_range(device, device_end, VMM_DEVICE | VMM_WRITE) &&
	    identity_range(ram_start, text, VMM_WRITE) &&
	    identity_range(text, user, VMM_EXEC) &&
	    identity_range(user, rodata, VMM_USER | VMM_EXEC) &&
	    identity_range(rodata, data, 0) &&
	    identity_range(data, ram_end, VMM_WRITE))
		return true;

	release_tables(kernel_space.root, L1_SHIFT);
	kernel_space.root = NULL;
	return false;
}

static bool make_task_space(struct task_space *task)
{
	if (!vmm_create(&task->vmm))
		return false;
	uint64_t stack;
	if (pmm_alloc(&stack)) {
		memset((void *)(uintptr_t)stack, 0, PAGE_SIZE);
		if (vmm_map(&task->vmm, STACK_PAGE, stack, VMM_USER | VMM_WRITE)) {
			task->stack = stack;
			return true;
		}
		release_page(stack);
	}
	vmm_destroy(&task->vmm);
	return false;
}

void arch_init(void)
{
	uint64_t mmfr0;
	__asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
	if (((mmfr0 >> 28) & 15) == 15)
		panic("CPU does not support 4 KiB translation granules");
	unsigned ips = mmfr0 & 15;
	/* Use the standard 48-bit descriptor format even on LPA/LPA2 cores. */
	if (ips > 5)
		ips = 5;
	static const unsigned pa_bits[] = { 32, 36, 40, 42, 44, 48 };
	pa_limit = 1ul << pa_bits[ips];
	if (!make_kernel_space())
		panic("out of memory building kernel page tables");

	/* 39-bit VA, 4 KiB pages, WBWA inner shareable walks, TTBR1 disabled. */
	uint64_t tcr = 25ul | (1ul << 8) | (1ul << 10) | (3ul << 12) |
		       (25ul << 16) | (1ul << 23) | (2ul << 30) | ((uint64_t)ips << 32);
	/* AttrIdx 0: Normal WBWA. AttrIdx 1: Device-nGnRnE. */
	__asm__ volatile("msr mair_el1, %0; msr tcr_el1, %1; isb"
			 :: "r"(0xfful), "r"(tcr) : "memory");
	select_space(&kernel_space);
	uint64_t sctlr;
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	sctlr |= (1ul << 19) | (1ul << 12) | (1ul << 2) | 1; /* WXN, I, C, M */
	__asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(sctlr) : "memory");

	for (unsigned i = 0; i < TASK_COUNT; ++i) {
		if (make_task_space(&tasks[i]))
			continue;
		while (i) {
			--i;
			vmm_destroy(&tasks[i].vmm);
			release_page(tasks[i].stack);
		}
		panic("out of memory building task address spaces");
	}
}

void arch_select(unsigned task)
{
	if (task >= TASK_COUNT || !vmm_activate(&tasks[task].vmm))
		panic("invalid task address space");
}

void arch_reset_stack(unsigned task)
{
	if (task >= TASK_COUNT || !tasks[task].vmm.root)
		panic("invalid task stack");
	memset((void *)(uintptr_t)tasks[task].stack, 0, PAGE_SIZE);
}

void arch_prepare(struct frame *frame, void (*entry)(uint64_t), uint64_t arg)
{
	*frame = (struct frame){ .x = { arg }, .pc = (uintptr_t)entry, .sp = VMM_USER_STACK_TOP,
				 .status = 0x340 }; /* EL0t, IRQ enabled */
}

static bool mapping_matches(const struct vmm_space *space, uint64_t va, uint64_t pa,
			    unsigned flags)
{
	struct vmm_mapping mapping;
	return vmm_lookup(space, va, &mapping) && mapping.physical == pa && mapping.flags == flags;
}

static bool initial_mappings_ok(void)
{
	struct vmm_mapping mapping;
	uint64_t last_ram_byte = page_down(board_ram_end) - 1;
	if (!mapping_matches(&kernel_space, BOARD_DEVICE_BASE, BOARD_DEVICE_BASE,
			     VMM_WRITE | VMM_DEVICE) ||
	    !mapping_matches(&kernel_space, (uintptr_t)__text, (uintptr_t)__text, VMM_EXEC) ||
	    !mapping_matches(&kernel_space, (uintptr_t)__rodata, (uintptr_t)__rodata, 0) ||
	    !mapping_matches(&kernel_space, (uintptr_t)__data, (uintptr_t)__data, VMM_WRITE) ||
	    !mapping_matches(&kernel_space, last_ram_byte, last_ram_byte, VMM_WRITE))
		return false;
	for (unsigned i = 0; i < TASK_COUNT; ++i) {
		const struct task_space *task = &tasks[i];
		if (!mapping_matches(&task->vmm, (uintptr_t)__user, (uintptr_t)__user,
				     VMM_USER | VMM_EXEC) ||
		    !mapping_matches(&task->vmm, STACK_PAGE, task->stack, VMM_USER | VMM_WRITE) ||
		    !mapping_matches(&task->vmm, task->stack, task->stack, VMM_WRITE) ||
		    vmm_lookup(&task->vmm, VMM_USER_STACK_GUARD, &mapping) ||
		    vmm_lookup(&task->vmm, VMM_USER_STACK_TOP, &mapping))
			return false;
		for (unsigned j = 0; j < i; ++j) {
			if (task->stack == tasks[j].stack)
				return false;
		}
	}
	return true;
}

static bool el1_writable(uint64_t va)
{
	uint64_t par;
	__asm__ volatile("at s1e1w, %1; isb; mrs %0, par_el1"
			 : "=r"(par) : "r"(va) : "memory");
	return !(par & 1); /* PAR_EL1.F */
}

static bool test_live_mappings(struct vmm_space *space, uint64_t first, uint64_t second)
{
	const uint64_t va = VMM_DYNAMIC_BASE;
	volatile uint64_t *alias = (volatile uint64_t *)(uintptr_t)va;
	volatile uint64_t *backing = (volatile uint64_t *)(uintptr_t)first;
	struct vmm_mapping mapping;
	uint64_t unmapped;

	if (!vmm_map(space, va, first, VMM_WRITE) ||
	    !mapping_matches(space, va + 7, first + 7, VMM_WRITE) ||
	    vmm_map(space, va, second, VMM_WRITE) ||
	    vmm_map(space, va + 1, second, VMM_WRITE) ||
	    vmm_map(space, va + PAGE_SIZE, second, VMM_USER | VMM_EXEC) ||
	    vmm_map(space, va + PAGE_SIZE, (uintptr_t)__user, VMM_USER | VMM_EXEC | VMM_WRITE) ||
	    vmm_map(space, va + PAGE_SIZE, (uintptr_t)__user, VMM_WRITE) ||
	    vmm_map(space, va + PAGE_SIZE, 1ul << 53, VMM_USER) ||
	    vmm_map(space, VMM_DYNAMIC_END, second, VMM_USER) ||
	    vmm_unmap(space, (uintptr_t)__text, NULL) ||
	    !vmm_activate(space) ||
	    vmm_destroy(space))
		return false;
	*alias = 0x1234;
	if (*backing != 0x1234 || !vmm_protect(space, va, 0) ||
	    !mapping_matches(space, va, first, 0) || *alias != 0x1234 ||
	    el1_writable(va) ||
	    !vmm_unmap(space, va, &unmapped) || unmapped != first ||
	    vmm_lookup(space, va, &mapping) || el1_writable(va))
		return false;

	*(volatile uint64_t *)(uintptr_t)second = 0x5678;
	return vmm_map(space, va, second, VMM_WRITE) && *alias == 0x5678;
}

bool vmm_self_test(void)
{
	if (!active_space || !initial_mappings_ok())
		return false;
	struct vmm_space space = { 0 };
	struct vmm_space *saved = active_space;
	size_t free_pages = pmm_free_pages();
	uint64_t first, second;
	if (!pmm_alloc(&first))
		return false;
	if (!pmm_alloc(&second)) {
		release_page(first);
		return false;
	}
	bool ok = vmm_create(&space) && test_live_mappings(&space, first, second);
	select_space(saved);
	if (space.root)
		vmm_destroy(&space);
	release_page(second);
	release_page(first);
	return ok && pmm_free_pages() == free_pages;
}
