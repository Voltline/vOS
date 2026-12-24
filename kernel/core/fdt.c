// FILE: kernel/core/fdt.c
// Minimal flattened device tree reader: finds RAM and the ranges the kernel must not use.

#include "fdt.h"

#define FDT_MAGIC      0xd00dfeedU
#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_NOP        4U
#define FDT_END        9U
#define FDT_MAX_DEPTH  8

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static uint64_t read_cells(const uint8_t *p, uint32_t cells)
{
    return cells == 2 ? be64(p) : be32(p);
}

static bool str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static bool name_is(const char *name, const char *base)
{
    // Matches "base" and "base@unit-address".
    while (*base && *name == *base) {
        name++;
        base++;
    }
    return *base == '\0' && (*name == '\0' || *name == '@');
}

static void add_reserved(struct fdt_memory *mem, uint64_t base, uint64_t size)
{
    if (size && mem->reserved_count < FDT_MAX_RESERVED) {
        mem->reserved[mem->reserved_count].base = base;
        mem->reserved[mem->reserved_count].size = size;
        mem->reserved_count++;
    }
}

bool fdt_read_memory(const uint8_t *dtb, struct fdt_memory *mem)
{
    memset(mem, 0, sizeof(*mem));
    if (!dtb || be32(dtb) != FDT_MAGIC) {
        return false;
    }
    uint32_t total = be32(dtb + 4);
    const uint8_t *structs = dtb + be32(dtb + 8);
    const uint8_t *strings = dtb + be32(dtb + 12);
    const uint8_t *end = dtb + total;
    add_reserved(mem, (uint64_t)(uintptr_t)dtb, total);

    // The memory reservation block: (address, size) pairs ending with a zero size.
    for (const uint8_t *r = dtb + be32(dtb + 16); r + 16 <= end && be64(r + 8); r += 16) {
        add_reserved(mem, be64(r), be64(r + 8));
    }

    // Cell sizes that apply to the children of each open node.
    uint32_t addr_cells[FDT_MAX_DEPTH + 1] = {2};
    uint32_t size_cells[FDT_MAX_DEPTH + 1] = {1};
    const char *names[FDT_MAX_DEPTH + 1] = {""};
    bool is_memory[FDT_MAX_DEPTH + 1] = {false};
    int depth = 0;

    const uint8_t *p = structs;
    while (p + 4 <= end) {
        uint32_t token = be32(p);
        p += 4;
        if (token == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            size_t len = 0;
            while (p + len < end && name[len]) {
                len++;
            }
            p += align_up(len + 1, 4);
            if (depth < FDT_MAX_DEPTH) {
                depth++;
                names[depth] = name;
                is_memory[depth] = depth == 2 && name_is(name, "memory"); // The root node is depth 1
                addr_cells[depth] = addr_cells[depth - 1];
                size_cells[depth] = size_cells[depth - 1];
            } else {
                return false;
            }
        } else if (token == FDT_END_NODE) {
            if (depth == 0) {
                return false;
            }
            depth--;
        } else if (token == FDT_PROP) {
            uint32_t len = be32(p);
            const char *prop = (const char *)(strings + be32(p + 4));
            const uint8_t *value = p + 8;
            p += 8 + align_up(len, 4);
            if (str_eq(prop, "#address-cells") && len == 4) {
                addr_cells[depth] = be32(value);
            } else if (str_eq(prop, "#size-cells") && len == 4) {
                size_cells[depth] = be32(value);
            } else if (str_eq(prop, "device_type") && depth == 2 && str_eq((const char *)value, "memory")) {
                is_memory[depth] = true;
            } else if (str_eq(prop, "reg") && depth >= 2) {
                // A node's reg is encoded with its parent's cell sizes.
                uint32_t ac = addr_cells[depth - 1], sc = size_cells[depth - 1];
                uint32_t entry = (ac + sc) * 4;
                bool reserved = depth == 3 && name_is(names[2], "reserved-memory");
                if (entry == 0 || (ac != 1 && ac != 2) || (sc != 1 && sc != 2)) {
                    continue;
                }
                for (uint32_t off = 0; off + entry <= len; off += entry) {
                    uint64_t base = read_cells(value + off, ac);
                    uint64_t size = read_cells(value + off + ac * 4, sc);
                    if (is_memory[depth] && mem->ram_size == 0) {
                        mem->ram_base = base;
                        mem->ram_size = size;
                    } else if (reserved) {
                        add_reserved(mem, base, size);
                    }
                }
            }
        } else if (token == FDT_END) {
            break;
        } else if (token != FDT_NOP) {
            return false;
        }
    }
    return mem->ram_size != 0;
}
