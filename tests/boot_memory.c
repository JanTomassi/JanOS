#include "boot_memory.h"

#include <assert.h>
#include <string.h>

static void put32(uint8_t *at, uint32_t value)
{
	for (unsigned i = 0; i < 4; ++i)
		at[i] = value >> (24 - 8 * i);
}

int main(void)
{
	/* One bank above 4 GiB, one reservation in the header, one via the
	 * reserved-memory node, and an initrd with 64-bit endpoints. */
	enum { REG = 0, TYPE = 4, ADDRESS = 16, SIZE = 31, RANGES = 43,
	       INITRD_START = 50, INITRD_END = 69 };
	const char strings[] = "reg\0device_type\0#address-cells\0#size-cells\0ranges\0"
			       "linux,initrd-start\0linux,initrd-end";
	const uint32_t structure[] = {
		1, 0,
		  3, 4, ADDRESS, 2,
		  3, 4, SIZE, 2,
		  1, 0x6d656d6f, 0x72794031, 0, /* memory@1 */
		    3, 7, TYPE, 0x6d656d6f, 0x72790000, /* memory */
		    3, 16, REG, 1, 0, 0, 0x800000,
		  2,
		  1, 0x72657365, 0x72766564, 0x2d6d656d, 0x6f727900, /* reserved-memory */
		    3, 4, ADDRESS, 2,
		    3, 4, SIZE, 2,
		    3, 0, RANGES,
		    1, 0x706f6f6c, 0, /* pool */
		      3, 16, REG, 1, 0x10000, 0, 0x1000,
		    2,
		  2,
		  1, 0x63686f73, 0x656e0000, /* chosen */
		    3, 8, INITRD_START, 1, 0x20000,
		    3, 8, INITRD_END, 1, 0x23000,
		  2,
		2, 9,
	};
	enum { RESERVE_OFFSET = 40, STRUCTURE_OFFSET = 72,
	       STRING_OFFSET = STRUCTURE_OFFSET + sizeof(structure) };
	uint8_t dtb[STRING_OFFSET + sizeof(strings)] = {0};
	const uint32_t header[] = {
		0xd00dfeed, sizeof(dtb), STRUCTURE_OFFSET, STRING_OFFSET, RESERVE_OFFSET,
		17, 16, 0, sizeof(strings), sizeof(structure),
	};
	for (size_t i = 0; i < sizeof(header) / sizeof(*header); ++i)
		put32(dtb + 4 * i, header[i]);
	put32(dtb + RESERVE_OFFSET, 1);
	put32(dtb + RESERVE_OFFSET + 4, 0x4000);
	put32(dtb + RESERVE_OFFSET + 12, 0x2000);
	for (size_t i = 0; i < sizeof(structure) / sizeof(*structure); ++i)
		put32(dtb + STRUCTURE_OFFSET + 4 * i, structure[i]);
	memcpy(dtb + STRING_OFFSET, strings, sizeof(strings));

	struct boot_memory memory;
	assert(boot_memory_read(&memory, dtb, sizeof(dtb)));
	assert(memory.dtb_size == sizeof(dtb));
	uint64_t base = UINT64_C(0x100000000);
	assert(memory.ram_count == 1 && memory.ram[0].base == base);
	assert(memory.ram[0].size == 0x800000);
	assert(memory.reserved_count == 3);
	assert(memory.reserved[0].base == base + 0x4000 && memory.reserved[0].size == 0x2000);
	assert(memory.reserved[1].base == base + 0x10000 && memory.reserved[1].size == 0x1000);
	assert(memory.reserved[2].base == base + 0x20000 && memory.reserved[2].size == 0x3000);
	assert(!boot_memory_read(&memory, dtb, sizeof(dtb) - 1));
	put32(dtb + STRING_OFFSET - 4, 0);
	assert(!boot_memory_read(&memory, dtb, sizeof(dtb)));
	return 0;
}
