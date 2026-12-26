#include "boot_memory.h"
#include "memory.h"

enum token { BEGIN_NODE = 1, END_NODE, PROP, NOP, END = 9 };

struct cells {
	uint32_t address, size;
};

struct node {
	const uint8_t *reg;
	size_t reg_size;
	bool enabled, memory, no_map;
};

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t number(const uint8_t *p, uint32_t cells)
{
	return cells == 2 ? (uint64_t)be32(p) << 32 | be32(p + 4) : be32(p);
}

static bool fits(size_t offset, size_t size, size_t limit)
{
	return offset <= limit && size <= limit - offset;
}

static bool add(struct phys_range *ranges, size_t *count, uint64_t base, uint64_t size)
{
	if (!size || *count >= BOOT_RANGE_LIMIT || size > UINT64_MAX - base)
		return false;
	ranges[(*count)++] = (struct phys_range){base, size};
	return true;
}

static bool read_reg(struct phys_range *ranges, size_t *count, const struct node *node,
		     struct cells cells)
{
	if (!node->enabled)
		return true;
	if (!node->reg_size || cells.address < 1 || cells.address > 2 ||
	    cells.size < 1 || cells.size > 2 || node->no_map)
		return false;
	size_t stride = 4 * (cells.address + cells.size);
	if (node->reg_size % stride)
		return false;
	for (size_t i = 0; i < node->reg_size; i += stride)
		if (!add(ranges, count, number(node->reg + i, cells.address),
			 number(node->reg + i + 4 * cells.address, cells.size)))
			return false;
	return true;
}

static bool read_nodes(struct boot_memory *out, const uint8_t *data, size_t size,
		       const uint8_t *strings, size_t string_size)
{
	struct cells root = {2, 1}, reserved = {2, 1};
	struct node node = {0};
	uint64_t initrd_start = 0, initrd_end = 0;
	bool in_reserved = false, in_chosen = false, ended_root = false;
	int depth = -1;
	for (size_t pos = 0; fits(pos, 4, size);) {
		uint32_t token = be32(data + pos);
		pos += 4;
		switch (token) {
		case BEGIN_NODE: {
			const uint8_t *end = memchr(data + pos, 0, size - pos);
			if (!end || ended_root)
				return false;
			const char *name = (const char *)data + pos;
			if (++depth == 1) {
				in_reserved = strcmp(name, "reserved-memory") == 0;
				in_chosen = strcmp(name, "chosen") == 0;
			}
			if (depth == 1 || (depth == 2 && in_reserved))
				node = (struct node){ .enabled = true };
			pos = ((size_t)(end - data) + 4) & ~(size_t)3;
			break;
		}
		case END_NODE:
			if (depth < 0)
				return false;
			if (depth == 2 && in_reserved &&
			    !read_reg(out->reserved, &out->reserved_count, &node, reserved))
				return false;
			if (depth == 1 && !in_reserved && node.memory &&
			    !read_reg(out->ram, &out->ram_count, &node, root))
				return false;
			ended_root = depth-- == 0;
			break;
		case PROP: {
			if (depth < 0 || !fits(pos, 8, size))
				return false;
			size_t len = be32(data + pos), name_pos = be32(data + pos + 4);
			pos += 8;
			if (!fits(pos, len, size) || name_pos >= string_size ||
			    !memchr(strings + name_pos, 0, string_size - name_pos))
				return false;
			const char *name = (const char *)strings + name_pos;
			const uint8_t *value = data + pos;
			if (depth == 0 || (depth == 1 && in_reserved)) {
				struct cells *cells = depth == 0 ? &root : &reserved;
				if (strcmp(name, "#address-cells") == 0 && len == 4)
					cells->address = be32(value);
				if (strcmp(name, "#size-cells") == 0 && len == 4)
					cells->size = be32(value);
				if (depth == 1 && strcmp(name, "ranges") == 0 && len != 0)
					return false;
			}
			if (depth == 1 && in_chosen &&
			    (strcmp(name, "linux,initrd-start") == 0 ||
			     strcmp(name, "linux,initrd-end") == 0)) {
				if (len != 4 && len != 8)
					return false;
				uint64_t *field = strcmp(name, "linux,initrd-start") == 0
					? &initrd_start : &initrd_end;
				*field = number(value, len / 4);
			}
			if ((depth == 1 && !in_reserved) || (depth == 2 && in_reserved)) {
				if (strcmp(name, "device_type") == 0)
					node.memory = len == 7 && memcmp(value, "memory", 7) == 0;
				if (strcmp(name, "status") == 0)
					node.enabled = (len == 5 && memcmp(value, "okay", 5) == 0) ||
						       (len == 3 && memcmp(value, "ok", 3) == 0);
				if (strcmp(name, "reg") == 0) {
					node.reg = value;
					node.reg_size = len;
				}
				if (strcmp(name, "no-map") == 0)
					node.no_map = true;
			}
			pos = (pos + len + 3) & ~(size_t)3;
			break;
		}
		case NOP:
			break;
		case END:
			return ended_root && out->ram_count &&
			       ((!initrd_start && !initrd_end) ||
				(initrd_end > initrd_start &&
				 add(out->reserved, &out->reserved_count, initrd_start,
				     initrd_end - initrd_start)));
		default:
			return false;
		}
	}
	return false;
}

bool boot_memory_read(struct boot_memory *out, const void *blob, size_t max_size)
{
	const uint8_t *dtb = blob;
	if (max_size < 40 || be32(dtb) != 0xd00dfeed || be32(dtb + 20) != 17)
		return false;
	size_t size = be32(dtb + 4);
	size_t structure = be32(dtb + 8), strings = be32(dtb + 12), reserve = be32(dtb + 16);
	size_t strings_size = be32(dtb + 32), structure_size = be32(dtb + 36);
	if (size < 40 || size > max_size || reserve < 40 || (reserve & 7) ||
	    structure < reserve || strings < structure ||
	    !fits(structure, structure_size, strings) || !fits(strings, strings_size, size))
		return false;
	*out = (struct boot_memory){ .dtb_size = size };
	for (size_t pos = reserve; fits(pos, 16, structure); pos += 16) {
		uint64_t base = number(dtb + pos, 2), length = number(dtb + pos + 8, 2);
		if (!base && !length)
			return read_nodes(out, dtb + structure, structure_size,
					  dtb + strings, strings_size);
		if (!add(out->reserved, &out->reserved_count, base, length))
			return false;
	}
	return false;
}
