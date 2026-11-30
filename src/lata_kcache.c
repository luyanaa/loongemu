/* LATA kernelcache loader. See loongemu/lata_kcache.h. */
#include <string.h>

#include "loongemu/lata_kcache.h"

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* ---- The per-format table ---------------------------------------------- */

/*
 * Field positions for the two Apple kernel-cache formats (dyld's
 * fixup-chains.h):
 *
 *   DYLD_CHAINED_PTR_ARM64E_KERNEL (7)
 *     target 43 | diversity 16 | addrDiv 1 | key 2 | next 11 | auth 1
 *   DYLD_CHAINED_PTR_64_KERNEL_CACHE (8)
 *     target 30 | cacheLevel 2 | diversity 16 | addrDiv 1 | key 2 | next 11 | auth 1
 *
 * In both, `next` starts at bit 51 and the auth bit is the top bit.  The one
 * field stated with less confidence is `next_unit`: whether a `next` step is
 * four or eight bytes.  It is one table entry per format on purpose, and
 * lata_kcache_chains_valid() is the guard that says the entry matches the
 * image: with the wrong unit, chains misalign or overrun a page, which is a
 * hard failure there instead of a corrupted kernel later.
 */
static const LataKcacheFormat g_formats[] = {
    { LATA_KCACHE_PTR_ARM64E_KERNEL, 43u, 51u, 11u, 8u, 63u,
      "arm64e-kernel" },
    { LATA_KCACHE_PTR_64_KERNEL_CACHE, 30u, 51u, 11u, 4u, 62u,
      "64-kernel-cache" },
};

const LataKcacheFormat *lata_kcache_format(uint32_t format)
{
    for (uint32_t i = 0; i < sizeof(g_formats) / sizeof(g_formats[0]); i++) {
        if (g_formats[i].format == format) {
            return &g_formats[i];
        }
    }
    return NULL;
}

uint64_t lata_kcache_rebase_value(const LataKcacheFormat *fmt, uint64_t raw,
                                  uint64_t vmin)
{
    uint64_t mask;

    if (fmt == NULL) {
        return 0;
    }
    mask = (UINT64_C(1) << fmt->target_bits) - 1u;
    /* The target is an offset from the image's link-time base: the kernel
     * runs at slide 0, so the value a slot becomes is vmin + target. */
    return vmin + (raw & mask);
}

/* ---- Parsing ----------------------------------------------------------- */

static void set_name(char out[17], const uint8_t *src)
{
    memcpy(out, src, 16);
    out[16] = '\0';
}

int lata_kcache_parse(LataKcache *kc, const void *image, size_t size)
{
    const uint8_t *p = image;
    uint32_t ncmds, sizeofcmds, off;

    if (kc == NULL || image == NULL || size < 32u) {
        return 0;
    }
    if (rd32(p) != LATA_KCACHE_MH_MAGIC_64) {
        return 0;
    }
    memset(kc, 0, sizeof(*kc));
    kc->image = p;
    kc->size = size;
    kc->filetype = rd32(p + 12);
    ncmds = rd32(p + 16);
    sizeofcmds = rd32(p + 20);
    if (sizeofcmds > size - 32u) {
        return 0;
    }
    off = 32u;
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd, cmdsize;

        if (off + 8u > 32u + sizeofcmds) {
            return 0;
        }
        cmd = rd32(p + off);
        cmdsize = rd32(p + off + 4u);
        if (cmdsize < 8u || off + cmdsize > 32u + sizeofcmds) {
            return 0;
        }
        if (cmd == LATA_KCACHE_LC_SEGMENT_64 && cmdsize >= 72u) {
            if (kc->nseg < LATA_KCACHE_MAX_SEGMENTS) {
                LataKcacheSegment *s = &kc->segment[kc->nseg++];

                set_name(s->name, p + off + 8u);
                s->vmaddr = rd64(p + off + 24u);
                s->vmsize = rd64(p + off + 32u);
                s->fileoff = rd64(p + off + 40u);
                s->filesize = rd64(p + off + 48u);
                s->maxprot = rd32(p + off + 56u);
                s->initprot = rd32(p + off + 60u);
            }
        } else if (cmd == LATA_KCACHE_LC_FILESET_ENTRY && cmdsize >= 32u) {
            if (kc->nentry < LATA_KCACHE_MAX_FILESETS) {
                LataKcacheEntry *e = &kc->entry[kc->nentry++];

                e->vmaddr = rd64(p + off + 8u);
                e->fileoff = rd64(p + off + 16u);
                e->entry_id = rd32(p + off + 24u);
            }
        } else if (cmd == LATA_KCACHE_LC_UNIXTHREAD) {
            /* flavor, count, then arm_thread_state64_t: pc at 256. */
            if (cmdsize >= 272u + 8u) {
                kc->entry_pc = rd64(p + off + 272u);
            }
        } else if (cmd == LATA_KCACHE_LC_DYLD_CHAINED_FIXUPS &&
                   cmdsize >= 16u) {
            kc->fixups_off = rd32(p + off + 8u);
            kc->fixups_size = rd32(p + off + 12u);
        }
        off += cmdsize;
    }

    /* The slide base: the lowest segment address.  __PAGEZERO is not part of
     * the image (it has no bytes), so it must not drag the base to zero. */
    kc->vmin = UINT64_MAX;
    for (uint32_t i = 0; i < kc->nseg; i++) {
        const LataKcacheSegment *s = &kc->segment[i];

        if (s->filesize == 0u && s->vmsize == 0u) {
            continue;
        }
        if (strcmp(s->name, "__PAGEZERO") == 0) {
            continue;
        }
        if (s->vmaddr < kc->vmin) {
            kc->vmin = s->vmaddr;
        }
    }
    if (kc->vmin == UINT64_MAX) {
        kc->vmin = 0;
    }
    if (kc->fixups_size != 0u &&
        (kc->fixups_off > size || kc->fixups_size > size - kc->fixups_off)) {
        return 0;
    }
    return 1;
}

const LataKcacheSegment *lata_kcache_segment(const LataKcache *kc,
                                             const char *name)
{
    if (kc == NULL || name == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < kc->nseg; i++) {
        if (strcmp(kc->segment[i].name, name) == 0) {
            return &kc->segment[i];
        }
    }
    return NULL;
}

uint64_t lata_kcache_segment_pa(const LataKcache *kc,
                                const LataKcacheSegment *seg, uint64_t base)
{
    if (kc == NULL || seg == NULL || seg->vmaddr < kc->vmin) {
        return 0;
    }
    return base + (seg->vmaddr - kc->vmin);
}

/* ---- The chained-fixup walk -------------------------------------------- */

/* The dyld_chained_starts_in_segment header is 22 bytes before page_start. */
#define KC_SEG_HEADER 22u
#define KC_PAGE_SIZE_FIELD 4u
#define KC_FORMAT_FIELD 6u
#define KC_SEGMENT_OFFSET_FIELD 8u
#define KC_PAGE_COUNT_FIELD 20u

static const uint8_t *starts_in_image(const LataKcache *kc, uint32_t *seg_count)
{
    const uint8_t *data;

    if (kc->fixups_off == 0u || kc->fixups_size < 28u) {
        return NULL;
    }
    data = kc->image + kc->fixups_off;
    {
        uint32_t starts_offset = rd32(data + 4u);

        if (starts_offset > kc->fixups_size - 4u) {
            return NULL;
        }
        *seg_count = rd32(data + starts_offset);
        if (4u + *seg_count * 4u > kc->fixups_size - starts_offset) {
            return NULL;
        }
        return data + starts_offset;
    }
}

int lata_kcache_fixups_begin(LataKcacheFixups *it, const LataKcache *kc)
{
    uint32_t seg_count = 0;

    if (it == NULL || kc == NULL) {
        return 0;
    }
    memset(it, 0, sizeof(*it));
    it->kc = kc;
    {
        const uint8_t *starts = starts_in_image(kc, &seg_count);

        if (starts == NULL) {
            /* No chained fixups at all is a valid (old-style) image. */
            return kc->fixups_size == 0u ? 1 : 0;
        }
        it->starts_off = (uint32_t)(starts - kc->image);
        it->seg_count = seg_count;
    }
    it->multi_pos = -1;
    return 1;
}

/* The starts struct of the current segment, or NULL when it has none. */
static const uint8_t *current_segment_starts(const LataKcacheFixups *it)
{
    const uint8_t *starts = it->kc->image + it->starts_off;
    uint32_t off = rd32(starts + 4u + it->cur_seg * 4u);

    if (off == 0u || off > it->kc->fixups_size) {
        return NULL;
    }
    return it->kc->image + it->kc->fixups_off + off;
}

/*
 * The next chain start: (segment, page, offset in page).  Walks the segment
 * starts table, the per-page markers (START_NONE skips a page, START_MULTI
 * names an overflow list whose first word is the count) and leaves the cursor
 * on the returned chain.  Returns 0 when the walk is over, -1 on malformed
 * data.
 */
static int next_chain(LataKcacheFixups *it, uint32_t *seg_out,
                      uint32_t *page_out, uint32_t *off_out)
{
    while (it->cur_seg < it->seg_count) {
        const uint8_t *seg = current_segment_starts(it);
        uint32_t page_count;
        const uint8_t *page_start;

        if (seg == NULL) {
            it->cur_seg++;
            it->cur_page = 0;
            it->multi_pos = -1;
            continue;
        }
        page_count = (uint32_t)((seg[KC_PAGE_COUNT_FIELD] |
                                 (seg[KC_PAGE_COUNT_FIELD + 1u] << 8)));
        page_start = seg + KC_SEG_HEADER;
        if (it->cur_page >= page_count) {
            it->cur_seg++;
            it->cur_page = 0;
            it->multi_pos = -1;
            continue;
        }
        {
            uint32_t marker = (uint32_t)(page_start[it->cur_page * 2u] |
                                         (page_start[it->cur_page * 2u + 1u]
                                          << 8));

            if (marker == LATA_KCACHE_CHAINED_PTR_START_NONE) {
                it->cur_page++;
                continue;
            }
            if ((marker & LATA_KCACHE_CHAINED_PTR_START_MULTI) != 0u) {
                /* A multi-start page: the marker carries an index into
                 * page_start[], where the first word is the chain count and
                 * the words after it are the chains' offsets.  START_NONE was
                 * matched above -- it has the same high bit. */
                uint32_t index =
                    marker & LATA_KCACHE_CHAINED_PTR_START_MULTI_MASK;
                uint32_t count = (uint32_t)(page_start[index * 2u] |
                                            (page_start[index * 2u + 1u]
                                             << 8));
                uint32_t pos = it->multi_pos < 0 ? 1 : (uint32_t)it->multi_pos;

                if (pos > count) {
                    it->cur_page++;
                    it->multi_pos = -1;
                    continue;
                }
                {
                    uint32_t value =
                        (uint32_t)(page_start[(index + pos) * 2u] |
                                   (page_start[(index + pos) * 2u + 1u]
                                    << 8));

                    it->multi_pos = (int)pos + 1;
                    *seg_out = it->cur_seg;
                    *page_out = it->cur_page;
                    *off_out = value;
                    return 1;
                }
            }
            *seg_out = it->cur_seg;
            *page_out = it->cur_page;
            *off_out = marker;
            it->cur_page++;
            it->multi_pos = -1;
            return 1;
        }
    }
    return 0;
}

int lata_kcache_fixups_next(LataKcacheFixups *it, LataKcacheFixup *out)
{
    const LataKcache *kc;

    if (it == NULL || out == NULL || it->kc == NULL) {
        return -1;
    }
    kc = it->kc;

    if (!it->chain_active) {
        uint32_t seg, page, off;
        const uint8_t *s;
        const LataKcacheFormat *fmt;
        uint64_t seg_fileoff, page_base;
        uint32_t page_size, format;
        int rc = next_chain(it, &seg, &page, &off);

        if (rc <= 0) {
            return rc;
        }
        it->cur_seg = seg;
        s = current_segment_starts(it);
        if (s == NULL) {
            return -1;
        }
        page_size = (uint32_t)(s[KC_PAGE_SIZE_FIELD] |
                               (s[KC_PAGE_SIZE_FIELD + 1u] << 8));
        format = (uint32_t)(s[KC_FORMAT_FIELD] |
                            (s[KC_FORMAT_FIELD + 1u] << 8));
        fmt = lata_kcache_format(format);
        if (fmt == NULL || page_size == 0u) {
            return -1;
        }
        seg_fileoff = rd64(s + KC_SEGMENT_OFFSET_FIELD);
        page_base = seg_fileoff + (uint64_t)page * page_size;
        it->chain_active = 1;
        it->chain_seg = seg;
        it->chain_format = format;
        it->chain_fileoff = page_base + off;
        it->chain_page_end = page_base + page_size;
    }

    {
        const LataKcacheFormat *fmt = lata_kcache_format(it->chain_format);
        uint64_t raw;
        uint32_t next;

        if (fmt == NULL || it->chain_fileoff + 8u > kc->size ||
            it->chain_fileoff + 8u > it->chain_page_end ||
            (it->chain_fileoff & 7u) != 0u) {
            return -1;
        }
        raw = rd64(kc->image + it->chain_fileoff);
        next = (uint32_t)((raw >> fmt->next_shift) &
                          ((UINT64_C(1) << fmt->next_bits) - 1u));
        out->seg = it->chain_seg;
        out->format = it->chain_format;
        out->raw = raw;
        out->next = next;
        out->auth = (uint32_t)((raw >> fmt->auth_shift) & 1u);
        out->fileoff = it->chain_fileoff;
        out->vmaddr = 0;
        for (uint32_t i = 0; i < kc->nseg; i++) {
            const LataKcacheSegment *seg = &kc->segment[i];

            if (it->chain_fileoff >= seg->fileoff &&
                it->chain_fileoff < seg->fileoff + seg->filesize) {
                out->vmaddr = seg->vmaddr +
                              (it->chain_fileoff - seg->fileoff);
                break;
            }
        }
        if (next == 0u) {
            it->chain_active = 0;
        } else {
            it->chain_fileoff += (uint64_t)next * fmt->next_unit;
        }
        return 1;
    }
}

int lata_kcache_chains_valid(const LataKcache *kc)
{
    LataKcacheFixups it;
    LataKcacheFixup f;

    if (!lata_kcache_fixups_begin(&it, kc)) {
        return -1;
    }
    for (;;) {
        int rc = lata_kcache_fixups_next(&it, &f);

        if (rc <= 0) {
            return rc;
        }
    }
}
