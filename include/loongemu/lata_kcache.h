/*
 * LATA kernelcache loader: the Mach-O side of a Darwin boot.
 *
 * A virtualized macOS kernel is not the `ARMd` Image the SBSA path boots; it
 * is a Mach-O kernel collection (`MH_FILESET`), and it arrives with every
 * interior pointer still packed in dyld's chained-fixup encoding.  Two things
 * have to happen before it can run at all:
 *
 *   1. the segments are placed at `pa = base + (vmaddr - vmin)`, so the image
 *      keeps its link-time addresses (slide 0);
 *   2. every chained-fixup slot is rewritten from its packed form into a real
 *      pointer.  A kernel with 1,001,004 of those slots, none applied, dies
 *      in `__DATA_CONST` long before it prints anything.
 *
 * This file does the parsing and the fixup walk and hands both to the board;
 * it does not know where RAM is.  What it reports:
 *
 *   - the segments, their vmaddrs and where they live in the file;
 *   - the `MH_FILESET` entries (one per kext) and the entry pc from
 *     `LC_UNIXTHREAD`;
 *   - a cursor over every chained-fixup slot: segment, vmaddr, file offset,
 *     raw packed value and the format that decoded it.
 *
 * The chained-fixup *mechanics* (page starts, the START_NONE/START_MULTI
 * markers, the per-page chain walk, the overflow lists) are pinned by tests
 * against synthetic images.  The two Apple pointer formats' bit positions
 * come from dyld's `fixup-chains.h`; they are stated once, in
 * `lata_kcache_format()`, and a board should run `lata_kcache_chains_valid()`
 * over a real kernelcache before trusting a rebase -- a wrong `next` unit
 * shows up there as a misaligned or over-running chain, not as a corrupted
 * kernel days later.
 */
#ifndef LOONGEMU_LATA_KCACHE_H
#define LOONGEMU_LATA_KCACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LATA_KCACHE_MAX_SEGMENTS 32u
#define LATA_KCACHE_MAX_FILESETS 512u

/* Mach-O constants used here. */
#define LATA_KCACHE_MH_MAGIC_64 0xfeedfacfu
#define LATA_KCACHE_MH_FILESET 0x0000000cu
#define LATA_KCACHE_MH_EXECUTE 0x00000002u
#define LATA_KCACHE_LC_SEGMENT_64 0x00000019u
#define LATA_KCACHE_LC_UNIXTHREAD 0x00000005u
#define LATA_KCACHE_LC_FILESET_ENTRY 0x80000035u
#define LATA_KCACHE_LC_DYLD_CHAINED_FIXUPS 0x80000034u

/* dyld chained-fixup constants. */
#define LATA_KCACHE_CHAINED_PTR_START_NONE 0xffffu
#define LATA_KCACHE_CHAINED_PTR_START_MULTI 0x8000u
#define LATA_KCACHE_CHAINED_PTR_START_LAST 0x8000u
/* The multi-start marker carries an index in its low bits: 0x8000 | index. */
#define LATA_KCACHE_CHAINED_PTR_START_MULTI_MASK 0x7fffu
#define LATA_KCACHE_PTR_ARM64E_KERNEL 7u
#define LATA_KCACHE_PTR_64_KERNEL_CACHE 8u

typedef struct LataKcacheSegment {
    char name[17];        /* NUL-terminated segname */
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
} LataKcacheSegment;

typedef struct LataKcacheEntry {
    uint64_t vmaddr;
    uint64_t fileoff;
    uint32_t entry_id;    /* offset into the entry-id string table */
} LataKcacheEntry;

typedef struct LataKcache {
    const uint8_t *image;
    size_t size;
    uint32_t filetype;
    uint32_t nseg;
    LataKcacheSegment segment[LATA_KCACHE_MAX_SEGMENTS];
    uint32_t nentry;
    LataKcacheEntry entry[LATA_KCACHE_MAX_FILESETS];
    uint64_t entry_pc;          /* LC_UNIXTHREAD pc; 0 when absent */
    uint32_t fixups_off;        /* LC_DYLD_CHAINED_FIXUPS dataoff */
    uint32_t fixups_size;       /* its datasize */
    uint64_t vmin;              /* lowest segment vmaddr: the slide base */
} LataKcache;

/* One chained-fixup slot. */
typedef struct LataKcacheFixup {
    uint32_t seg;        /* segment index */
    uint32_t format;     /* the dyld pointer_format that decoded it */
    uint64_t vmaddr;     /* the slot's vmaddr */
    uint64_t fileoff;    /* where the packed value lives in the image */
    uint64_t raw;        /* the packed 64-bit value */
    uint32_t next;       /* the raw `next` field */
    uint32_t auth;       /* 1 when the slot carries the auth bit */
} LataKcacheFixup;

/* A per-format decoding: where the fields sit and how `next` counts. */
typedef struct LataKcacheFormat {
    uint32_t format;
    uint32_t target_bits;   /* the target field width */
    uint32_t next_shift;
    uint32_t next_bits;
    uint32_t next_unit;     /* bytes per `next` step */
    uint32_t auth_shift;    /* 0 when the format has no auth bit */
    const char *name;
} LataKcacheFormat;

/* Parse a kernel cache / Mach-O image.  Returns 1 on success, 0 when the image
 * is not a 64-bit Mach-O or a load command runs past the end. */
int lata_kcache_parse(LataKcache *kc, const void *image, size_t size);

/* A segment by name ("__TEXT", "__DATA_CONST", ...), or NULL. */
const LataKcacheSegment *lata_kcache_segment(const LataKcache *kc,
                                             const char *name);

/* The physical address a segment is placed at, slide 0: `base + (vmaddr -
 * vmin)`.  0 when the segment is not part of the lowest-address group. */
uint64_t lata_kcache_segment_pa(const LataKcache *kc,
                                const LataKcacheSegment *seg,
                                uint64_t base);

/* The decoding for a pointer format, or NULL when this loader does not model
 * it (the caller must then refuse the image rather than guess). */
const LataKcacheFormat *lata_kcache_format(uint32_t format);

/* The value a slot becomes at slide 0: `vmin + target`.  Returns 0 for a
 * format this loader does not model. */
uint64_t lata_kcache_rebase_value(const LataKcacheFormat *fmt, uint64_t raw,
                                  uint64_t vmin);

/* ---- The fixup cursor -------------------------------------------------- */

typedef struct LataKcacheFixups {
    const LataKcache *kc;
    uint32_t starts_off;      /* dyld_chained_starts_in_image, absolute */
    uint32_t seg_count;
    uint32_t cur_seg;         /* the segment whose page table is being read */
    uint32_t cur_page;        /* the next page to look at */
    int multi_pos;            /* offset inside an overflow list, or -1 */
    /* The chain being walked: it belongs to one page of one segment. */
    int chain_active;
    uint32_t chain_seg;
    uint32_t chain_format;
    uint64_t chain_fileoff;
    uint64_t chain_page_end;
} LataKcacheFixups;

int lata_kcache_fixups_begin(LataKcacheFixups *it, const LataKcache *kc);
/* 1: one slot filled; 0: the walk is over; -1: the image's fixup data is
 * malformed (a page start past the segment, a chain past the page). */
int lata_kcache_fixups_next(LataKcacheFixups *it, LataKcacheFixup *out);

/*
 * Walk every chain without emitting values and report the first structural
 * problem (0 = none).  This is the guard that says the format table's `next`
 * unit matches the image: a wrong unit makes chains misalign or overrun,
 * which this catches before a single pointer is rewritten.
 */
int lata_kcache_chains_valid(const LataKcache *kc);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_KCACHE_H */
