/* LATA SBSA device-tree writer. See lata-fdt.h. */
#include <string.h>

#include "include/lata-fdt.h"

/* Weak trace hook: the bare-metal driver overrides it with a UART print. */
__attribute__((weak)) void lata_fdt_trace(const char *msg) { (void)msg; }

static void put_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static uint32_t align4(uint32_t value)
{
    return (value + 3u) & ~3u;
}

static bool reserve(LataFdt *fdt, uint32_t bytes)
{
    if (fdt->failed || fdt->struct_off + fdt->struct_len + bytes > fdt->cap) {
        fdt->failed = true;
        return false;
    }
    return true;
}

static void append_bytes(LataFdt *fdt, const void *data, uint32_t len)
{
    if (!reserve(fdt, align4(len))) {
        return;
    }
    memcpy(fdt->buf + fdt->struct_off + fdt->struct_len, data, len);
    if (len & 3u) {
        memset(fdt->buf + fdt->struct_off + fdt->struct_len + len, 0,
               4u - (len & 3u));
    }
    fdt->struct_len += align4(len);
}

static void append_cell(LataFdt *fdt, uint32_t value)
{
    uint8_t cell[4];

    put_be32(cell, value);
    append_bytes(fdt, cell, sizeof(cell));
}

void lata_fdt_begin(LataFdt *fdt, uint8_t *buf, uint32_t cap)
{
    memset(fdt, 0, sizeof(*fdt));
    fdt->buf = buf;
    fdt->cap = cap;
    /* The strings block grows forward from the top of the buffer; the
     * struct block grows from just after the header and the two must not
     * meet (reserve() checks the struct side, string_offset the strings). */
    fdt->strings_off = cap >= 512u ? cap - 512u : 0u;
    /* Build the struct block past the header and the worst-case memrsvmap
     * (LATA_FDT_MAX_MEMRESERVE entries + terminator); finish() moves it down
     * to the actual memrsvmap end. Building it at 0 would put it under the
     * header, and the "move only if != 0" check would then skip the move. */
    fdt->struct_off = 40u + (LATA_FDT_MAX_MEMRESERVE + 1u) * 16u;
}

/* ---- /memreserve/: entries the guest must not place the kernel over ---- */

int lata_fdt_add_memreserve(LataFdt *fdt, uint64_t addr, uint64_t size)
{
    if (fdt == NULL || fdt->memreserve_count >= LATA_FDT_MAX_MEMRESERVE) {
        return 0;
    }
    fdt->memreserve[fdt->memreserve_count].addr = addr;
    fdt->memreserve[fdt->memreserve_count].size = size;
    fdt->memreserve_count++;
    return 1;
}

bool lata_fdt_finish(LataFdt *fdt, uint32_t *size)
{
    /* The memreserve list sits right after the header; the struct block
     * follows it and the strings block follows the struct. All header fields
     * are written last, from the final geometry. */
    uint32_t rsvmap_len = (fdt->memreserve_count + 1u) * 16u;
    uint32_t struct_off = 40u + rsvmap_len;

    if (fdt->failed || fdt->buf == NULL) {
        return false;
    }
    /* Move the struct block from its build position down to just after the
     * actual memrsvmap. */
    if (fdt->struct_off != struct_off) {
        memmove(fdt->buf + struct_off, fdt->buf + fdt->struct_off,
                fdt->struct_len);
        fdt->struct_off = struct_off;
    }
    /* FDT_END token after the last END_NODE (appends at struct_off+len). */
    append_cell(fdt, LATA_FDT_END);
    if (struct_off + fdt->struct_len + fdt->strings_len > fdt->cap) {
        fdt->failed = true;
        return false;
    }
    memcpy(fdt->buf + struct_off + fdt->struct_len,
           fdt->buf + fdt->strings_off, fdt->strings_len);
    /* memreserve entries, then the (0,0) terminator. */
    for (uint32_t i = 0; i < fdt->memreserve_count; i++) {
        put_be32(fdt->buf + 40u + 16u * i,
                 (uint32_t)(fdt->memreserve[i].addr >> 32));
        put_be32(fdt->buf + 40u + 16u * i + 4,
                 (uint32_t)fdt->memreserve[i].addr);
        put_be32(fdt->buf + 40u + 16u * i + 8,
                 (uint32_t)(fdt->memreserve[i].size >> 32));
        put_be32(fdt->buf + 40u + 16u * i + 12,
                 (uint32_t)fdt->memreserve[i].size);
    }
    put_be32(fdt->buf + 40u + 16u * fdt->memreserve_count, 0);
    put_be32(fdt->buf + 40u + 16u * fdt->memreserve_count + 4, 0);
    put_be32(fdt->buf + 40u + 16u * fdt->memreserve_count + 8, 0);
    put_be32(fdt->buf + 40u + 16u * fdt->memreserve_count + 12, 0);
    /* Header: magic, totalsize, off_struct, off_strings, off_memrsvmap,
     * version, last_comp_version, boot_cpuid, size_strings, size_struct. */
    put_be32(fdt->buf + 0, LATA_FDT_MAGIC);
    put_be32(fdt->buf + 4, struct_off + fdt->struct_len + fdt->strings_len);
    put_be32(fdt->buf + 8, struct_off);
    put_be32(fdt->buf + 12, struct_off + fdt->struct_len);
    put_be32(fdt->buf + 16, 40u);
    put_be32(fdt->buf + 20, LATA_FDT_VERSION);
    put_be32(fdt->buf + 24, LATA_FDT_LAST_COMP_VERSION);
    put_be32(fdt->buf + 28, fdt->boot_cpu);
    put_be32(fdt->buf + 32, fdt->strings_len);
    put_be32(fdt->buf + 36, fdt->struct_len);
    *size = struct_off + fdt->struct_len + fdt->strings_len;
    return !fdt->failed;
}

void lata_fdt_begin_node(LataFdt *fdt, const char *name)
{
    lata_fdt_trace(name);
    append_cell(fdt, LATA_FDT_BEGIN_NODE);
    append_bytes(fdt, name, (uint32_t)strlen(name) + 1u);
}

void lata_fdt_end_node(LataFdt *fdt)
{
    append_cell(fdt, LATA_FDT_END_NODE);
}

static uint32_t string_offset(LataFdt *fdt, const char *name)
{
    uint32_t len = (uint32_t)strlen(name) + 1u;

    for (uint32_t i = 0; i < fdt->strings_len; i++) {
        if (strcmp((const char *)fdt->buf + fdt->strings_off + i, name) == 0) {
            return i;
        }
        i += (uint32_t)strlen((const char *)fdt->buf + fdt->strings_off + i);
    }
    if (fdt->strings_off + fdt->strings_len + len > fdt->cap) {
        fdt->failed = true;
        return 0;
    }
    memcpy(fdt->buf + fdt->strings_off + fdt->strings_len, name, len);
    fdt->strings_len += len;
    return fdt->strings_len - len;
}

#define LATA_FDT_TRACE_UART ((volatile unsigned char *)0x1fe001e0)
#ifdef LATA_MACHINE_TRACE
/* Char-level trace for bare images: straight to the UART. */
#define LATA_FDT_TRACE_UART ((volatile unsigned char *)0x1fe001e0)
static void fdt_trace_c(const char *name)
{
    while (*name) {
        *LATA_FDT_TRACE_UART = (unsigned char)*name++;
    }
    *LATA_FDT_TRACE_UART = '\r';
    *LATA_FDT_TRACE_UART = '\n';
}
#else
static void fdt_trace_c(const char *name) { (void)name; }
#endif

void lata_fdt_prop_cells(LataFdt *fdt, const char *name, const uint32_t *cells,
                         uint32_t count)
{
    uint32_t off;

    fdt_trace_c(name);
    lata_fdt_trace(name);
    off = string_offset(fdt, name);
    if (fdt->failed) {
        return;
    }
    append_cell(fdt, LATA_FDT_PROP);
    append_cell(fdt, count * 4u);
    append_cell(fdt, off);
    for (uint32_t i = 0; i < count; i++) {
        append_cell(fdt, cells[i]);
    }
}

void lata_fdt_prop_u32(LataFdt *fdt, const char *name, uint32_t value)
{
    lata_fdt_prop_cells(fdt, name, &value, 1);
}

void lata_fdt_prop_u64(LataFdt *fdt, const char *name, uint64_t value)
{
    uint32_t cells[2] = { (uint32_t)(value >> 32), (uint32_t)value };

    lata_fdt_prop_cells(fdt, name, cells, 2);
}

void lata_fdt_prop_empty(LataFdt *fdt, const char *name)
{
    uint32_t off;

    lata_fdt_trace(name);
    off = string_offset(fdt, name);
    if (fdt->failed) {
        return;
    }
    append_cell(fdt, LATA_FDT_PROP);
    append_cell(fdt, 0);
    append_cell(fdt, off);
}

void lata_fdt_prop_str(LataFdt *fdt, const char *name, const char *value)
{
    uint32_t off;

    lata_fdt_trace(name);
    off = string_offset(fdt, name);
    uint32_t len = (uint32_t)strlen(value) + 1u;

    if (fdt->failed) {
        return;
    }
    append_cell(fdt, LATA_FDT_PROP);
    append_cell(fdt, len);
    append_cell(fdt, off);
    append_bytes(fdt, value, len);
}
