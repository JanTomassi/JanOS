#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "page.h"

/* The last 1 GiB of TTBR0 is private to each address space. */
#define VMM_DYNAMIC_BASE (511ul << 30)
#define VMM_DYNAMIC_END (512ul << 30)
/* The demo stack grows down by one page; the pages above and below are guards. */
#define VMM_USER_STACK_TOP (VMM_DYNAMIC_END - PAGE_SIZE)
#define VMM_USER_STACK_GUARD (VMM_USER_STACK_TOP - 2 * PAGE_SIZE)

enum vmm_flags {
	VMM_WRITE = 1u << 0,
	VMM_USER = 1u << 1,
	VMM_EXEC = 1u << 2,
	VMM_DEVICE = 1u << 3, /* Reported by lookup only. */
};

struct vmm_mapping {
	uint64_t physical;
	unsigned flags;
};

/* Zero-initialize before creation. Do not copy a live address space. */
struct vmm_space {
	uint64_t *root;
};

/* Run at EL1 with interrupts masked, after arch_init(). */
bool vmm_create(struct vmm_space *space);
bool vmm_destroy(struct vmm_space *space); /* Fails for the active space. */
bool vmm_activate(struct vmm_space *space); /* NULL selects the kernel space. */

/*
 * Map one aligned page. Read access is implicit; VMM_USER grants EL0 access.
 * The caller owns mapped frames and keeps them allocated while mapped.
 * Only allocated PMM frames and read-only linked user code can be mapped here.
 * Managed RAM cannot be executable while it has a writable identity alias.
 * Mapping over an existing entry and changing shared mappings both fail.
 */
bool vmm_map(struct vmm_space *space, uint64_t va, uint64_t pa, unsigned flags);
bool vmm_unmap(struct vmm_space *space, uint64_t va, uint64_t *pa);
bool vmm_protect(struct vmm_space *space, uint64_t va, unsigned flags);

/* Reports the physical byte address and permissions, including shared mappings. */
bool vmm_lookup(const struct vmm_space *space, uint64_t va, struct vmm_mapping *mapping);
bool vmm_self_test(void);
