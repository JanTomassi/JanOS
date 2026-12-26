#pragma once
#include "pmm.h"

#define BOOT_RANGE_LIMIT 32

struct boot_memory {
	struct phys_range ram[BOOT_RANGE_LIMIT], reserved[BOOT_RANGE_LIMIT];
	size_t ram_count, reserved_count;
	uint32_t dtb_size;
};

/* Read memory ranges from a version 17 flattened device tree. */
bool boot_memory_read(struct boot_memory *out, const void *blob, size_t max_size);
