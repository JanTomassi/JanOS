#pragma once
#include <kernel/multiboot.h>

#include <stddef.h>
#include <stdlib.h>
#include <stdint.h>
#include <list.h>

#define VMM_ENTRY_PRESENT_BIT (1 << 0)
#define VMM_ENTRY_READ_WRITE_BIT (1 << 1)
#define VMM_ENTRY_USER_SUPER_BIT (1 << 2)
#define VMM_ENTRY_WRITE_THROUGH_BIT (1 << 3)
#define VMM_ENTRY_CACHE_DISABLE_BIT (1 << 4)
#define VMM_ENTRY_ACCESSED_DISABLE_BIT (1 << 5)
#define VMM_ENTRY_DIRTY (1 << 6)
#define VMM_ENTRY_PAGE_SIZE_BIT (1 << 7)
#define VMM_ENTRY_GLOBAL_BIT (1 << 8)
#define VMM_ENTRY_PAGE_ATTRIBUTE_BIT (1 << 12)
#define VMM_ENTRY_RESERVED_BIT (1 << 21)

#define VMM_ENTRY_AVAILABLE_4K_BIT ((1 << 6) | (0b1111 << 8))
#define VMM_ENTRY_LOCATION_4K_BITS (0xfffff << 12)

#define VMM_ENTRY_LOCATION_4M_LOW_BITS (0x3ff << 22)
#define VMM_ENTRY_LOCATION_4M_HIGHT_BITS (0xff << 13)

#define PAGE_SIZE (4096)
#define VMM_RECURSIVE_PT_BASE ((uintptr_t)0xFFC00000)
#define VMM_RECURSIVE_PD_ADDR ((uintptr_t)0xFFFFF000)
uintptr_t round_up_to_page(uintptr_t x);
uintptr_t round_down_to_page(uintptr_t x);

extern uint32_t initial_page_dir[1024];

enum VMM_PAGE_FLAGS {
	VMM_PAGE_FLAG_PRESENT_BIT = (1 << 0),
	VMM_PAGE_FLAG_READ_WRITE_BIT = (1 << 1),
	VMM_PAGE_FLAG_USER_SUPER_BIT = (1 << 2),
	VMM_PAGE_FLAG_WRITE_THROUGH_BIT = (1 << 3),
	VMM_PAGE_FLAG_CACHE_DISABLE_BIT = (1 << 4),
	VMM_PAGE_FLAG_ACCESSED_DISABLE_BIT = (1 << 5),
	VMM_PAGE_FLAG_DIRTY = (1 << 6),
	VMM_PAGE_FLAG_PAGE_SIZE_BIT = (1 << 7),
	VMM_PAGE_FLAG_GLOBAL_BIT = (1 << 8),
	VMM_PAGE_FLAG_PAGE_ATTRIBUTE_BIT = (1 << 12)
};

struct vmm_entry {
	void *ptr;
	size_t size;
	uint16_t flags;
	struct list_head list;
};

struct vmm_stats {
	size_t used_bytes;
	size_t free_bytes;
	size_t used_ranges;
	size_t free_ranges;
	size_t metadata_bytes;
};

void *vmm_phy_addr(const void *vir_addr);
void *vmm_vir_addr(const void *phy_addr);

void vmm_init(const struct multiboot_tag_elf_sections *elf_tag, const struct vmm_entry *preserved_entries, size_t preserved_entry_count);
void vmm_finish_init(const struct multiboot_tag_elf_sections *elf_tag, const struct vmm_entry *preserved_entries, size_t preserved_entry_count);
void map_pages(const fatptr_t *physaddr, const struct vmm_entry *virt_mem);
void map_page(const void *phy_addr, const void *virt_addr, const uint16_t virt_flags);
void unmap_page(const void* phy_mem, const void *virt_addr);
void unmap_pages(const fatptr_t *phy_mem, const struct vmm_entry *virt_mem);

/* Page-directory operations used by process address spaces. */
bool vmm_page_directory_create(fatptr_t *page_directory);
bool vmm_page_directory_destroy(fatptr_t page_directory);
bool vmm_page_directory_map(const fatptr_t *page_directory, const fatptr_t *physical,
                            uintptr_t virtual_address, uint16_t flags);
bool vmm_page_directory_unmap(const fatptr_t *page_directory, uintptr_t virtual_address);
bool vmm_page_directory_protect(const fatptr_t *page_directory,
                                  uintptr_t virtual_address, uint16_t flags);
bool vmm_page_directory_get_flags(const fatptr_t *page_directory,
                                  uintptr_t virtual_address, uint16_t *flags);
bool vmm_page_directory_activate(const fatptr_t *page_directory);
bool vmm_page_directory_is_active(const fatptr_t *page_directory);
const fatptr_t *vmm_kernel_page_directory(void);

struct vmm_entry *vmm_alloc(size_t req_size, uint8_t flags);
void vmm_free(const void *ptr);
void vmm_get_stats(struct vmm_stats *stats);
void vmm_release_init(void);
