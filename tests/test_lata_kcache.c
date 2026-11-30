/*
 * The kernelcache loader, against synthetic images.
 *
 * A synthetic image is the only honest test here: it says exactly which byte
 * the walk is supposed to read.  What is pinned:
 *
 *   - the Mach-O side: segments, the MH_FILESET entries, the LC_UNIXTHREAD
 *     entry pc, the slide base;
 *   - the chained-fixup *mechanics*: page starts, START_NONE, START_MULTI
 *     overflow lists, the per-page chain walk with its `next` field, and the
 *     refusal of a chain that leaves its page (which is what a wrong `next`
 *     unit looks like);
 *   - the rebase value at slide 0, and the auth bit being reported rather
 *     than silently dropped.
 *
 * The two Apple pointer formats' field positions come from dyld's
 * fixup-chains.h and are exercised with values this test encodes, so a wrong
 * table shows up as a failure here rather than as a corrupted kernel later.
 */
#include <stdio.h>
#include <string.h>

#include "loongemu/lata_kcache.h"

static int checks;
static int failures;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("lata_kcache: FAIL %s\n", msg);                           \
        }                                                                    \
    } while (0)

static uint8_t image[0x10000];

static void put32(uint32_t off, uint32_t value)
{
    image[off + 0] = (uint8_t)value;
    image[off + 1] = (uint8_t)(value >> 8);
    image[off + 2] = (uint8_t)(value >> 16);
    image[off + 3] = (uint8_t)(value >> 24);
}

static void put64(uint32_t off, uint64_t value)
{
    put32(off, (uint32_t)value);
    put32(off + 4, (uint32_t)(value >> 32));
}

static void put16(uint32_t off, uint32_t value)
{
    image[off + 0] = (uint8_t)value;
    image[off + 1] = (uint8_t)(value >> 8);
}

static void set_name(uint32_t off, const char *name)
{
    memset(image + off, 0, 16);
    memcpy(image + off, name, strlen(name));
}

/* The addresses the synthetic kernel links at. */
#define VM_TEXT UINT64_C(0xfffffe0000004000)
#define VM_DATA UINT64_C(0xfffffe0000008000)
#define OFF_TEXT 0x1000u
#define OFF_DATA 0x5000u
#define SEG_SIZE 0x4000u
#define OFF_ENTRY 0x9000u

typedef struct Builder {
    uint32_t ncmds;
    uint32_t cmds_off;
    uint32_t seg_count;   /* segments, for the fixups table */
} Builder;

static void begin_image(Builder *b, uint32_t filetype)
{
    memset(image, 0, sizeof(image));
    put32(0, 0xfeedfacfu);
    put32(4, 0x0100000cu);       /* CPU_TYPE_ARM64 */
    put32(12, filetype);
    b->ncmds = 0;
    b->cmds_off = 32u;
    b->seg_count = 0;
}

static void add_segment(Builder *b, const char *name, uint64_t vmaddr,
                        uint64_t fileoff, uint64_t filesize)
{
    uint32_t off = b->cmds_off;

    put32(off, 0x19u);           /* LC_SEGMENT_64 */
    put32(off + 4, 72u);
    set_name(off + 8, name);
    put64(off + 24, vmaddr);
    put64(off + 32, filesize);   /* vmsize */
    put64(off + 40, fileoff);
    put64(off + 48, filesize);
    put32(off + 56, 7u);
    put32(off + 60, 7u);
    put32(off + 64, 0u);         /* nsects */
    b->cmds_off += 72u;
    b->ncmds++;
    b->seg_count++;
}

static void add_fileset_entry(Builder *b)
{
    uint32_t off = b->cmds_off;

    put32(off, 0x80000035u);     /* LC_FILESET_ENTRY */
    put32(off + 4, 32u);
    put64(off + 8, VM_DATA);
    put64(off + 16, OFF_DATA);
    put32(off + 24, 0u);
    b->cmds_off += 32u;
    b->ncmds++;
}

static void add_entry_pc(Builder *b, uint64_t pc)
{
    uint32_t off = b->cmds_off;

    put32(off, 0x5u);            /* LC_UNIXTHREAD */
    put32(off + 4, 288u);
    put32(off + 8, 6u);          /* ARM_THREAD_STATE64 */
    put32(off + 12, 68u);
    put64(off + 16 + 256u, pc);  /* pc at state offset 256 */
    b->cmds_off += 288u;
    b->ncmds++;
}

static void add_fixups_command(Builder *b, uint32_t dataoff, uint32_t size)
{
    uint32_t off = b->cmds_off;

    put32(off, 0x80000034u);     /* LC_DYLD_CHAINED_FIXUPS */
    put32(off + 4, 16u);
    put32(off + 8, dataoff);
    put32(off + 12, size);
    b->cmds_off += 16u;
    b->ncmds++;
}

static void finish_header(Builder *b, uint32_t filetype)
{
    put32(12, filetype);
    put32(16, b->ncmds);
    put32(20, b->cmds_off - 32u);
}

/* Encode a kernel-cache pointer: target in bits 0.., next at 51, auth at 62
 * (format 8). */
static uint64_t ptr8(uint64_t target, uint32_t next, uint32_t auth)
{
    return (target & 0x3fffffffu) | ((uint64_t)next << 51) |
           ((uint64_t)(auth & 1u) << 62);
}

/* Build the standard image: two segments, one fileset entry, an entry pc and
 * a two-page fixups table where page 0 holds a three-slot chain. */
static void build_standard(Builder *b, uint32_t pointer_format)
{
    uint32_t fix_off = OFF_ENTRY;
    uint32_t starts = fix_off + 28u;      /* after the fixups header */
    uint32_t seg1_starts = starts + 4u + 8u;
    uint32_t page0 = 0x100u;

    begin_image(b, 0x0cu);
    add_segment(b, "__TEXT", VM_TEXT, OFF_TEXT, SEG_SIZE);
    add_segment(b, "__DATA_CONST", VM_DATA, OFF_DATA, SEG_SIZE);
    add_fileset_entry(b);
    add_entry_pc(b, VM_TEXT);
    add_fixups_command(b, fix_off, 28u + 4u + 8u + 22u + 8u);
    finish_header(b, 0x0cu);

    /* dyld_chained_fixups_header: version 0, starts at +28. */
    put32(fix_off + 4, 28u);
    /* starts_in_image: seg_count 2, offsets (segment 0 has none). */
    put32(starts, 2u);
    put32(starts + 4u, 0u);
    put32(starts + 8u, seg1_starts - fix_off);
    /* segment 1 starts: size, page_size 0x4000, format, segment_offset,
     * max_valid_pointer, page_count 2, page_start {0x100, NONE}. */
    put32(seg1_starts, 22u + 4u);
    put16(seg1_starts + 4u, SEG_SIZE);
    put16(seg1_starts + 6u, (uint32_t)pointer_format);
    put64(seg1_starts + 8u, OFF_DATA);
    put16(seg1_starts + 20u, 2u);
    put16(seg1_starts + 22u, page0);
    put16(seg1_starts + 24u, LATA_KCACHE_CHAINED_PTR_START_NONE);

    /* The chain: 0x100 -> 0x120 -> 0x130 -> end. */
    put64(OFF_DATA + page0, ptr8(0x1000u, 8u, 0u));
    put64(OFF_DATA + 0x120u, ptr8(0x2000u, 4u, 1u));
    put64(OFF_DATA + 0x130u, ptr8(0x3000u, 0u, 0u));
}

static void check_parse(void)
{
    static Builder b;
    static LataKcache kc;

    build_standard(&b, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1,
          "the synthetic kernelcache parses");
    CHECK(kc.filetype == LATA_KCACHE_MH_FILESET, "the file type is MH_FILESET");
    CHECK(kc.nseg == 2u, "both segments are found");
    CHECK(kc.nentry == 1u && kc.entry[0].vmaddr == VM_DATA &&
              kc.entry[0].fileoff == OFF_DATA,
          "the fileset entry is found");
    CHECK(kc.entry_pc == VM_TEXT, "the entry pc comes from LC_UNIXTHREAD");
    CHECK(kc.vmin == VM_TEXT, "the slide base is the lowest segment");
    CHECK(kc.fixups_off == OFF_ENTRY && kc.fixups_size != 0u,
          "the chained-fixups command is found");

    {
        const LataKcacheSegment *text = lata_kcache_segment(&kc, "__TEXT");
        const LataKcacheSegment *data = lata_kcache_segment(&kc, "__DATA_CONST");

        CHECK(text != NULL && text->vmaddr == VM_TEXT, "__TEXT is found");
        CHECK(data != NULL && data->fileoff == OFF_DATA,
              "__DATA_CONST is found");
        CHECK(lata_kcache_segment(&kc, "__NOPE") == NULL,
              "an absent segment is NULL");
        CHECK(lata_kcache_segment_pa(&kc, data, UINT64_C(0xd9e00000)) ==
                  UINT64_C(0xd9e00000) + 0x4000u,
              "slide 0 places a segment at base + (vmaddr - vmin)");
        CHECK(lata_kcache_segment_pa(&kc, text, UINT64_C(0xd9e00000)) ==
                  UINT64_C(0xd9e00000),
              "the lowest segment lands at the base");
    }
}

static void check_formats(void)
{
    const LataKcacheFormat *f7 = lata_kcache_format(
        LATA_KCACHE_PTR_ARM64E_KERNEL);
    const LataKcacheFormat *f8 = lata_kcache_format(
        LATA_KCACHE_PTR_64_KERNEL_CACHE);

    CHECK(f7 != NULL && f7->next_shift == 51u && f7->next_bits == 11u,
          "the arm64e-kernel format decodes next at bit 51");
    CHECK(f7 != NULL && f7->auth_shift == 63u,
          "the arm64e-kernel auth bit is the top bit");
    CHECK(f8 != NULL && f8->target_bits == 30u && f8->auth_shift == 62u,
          "the 64-kernel-cache format carries a 30-bit target");
    CHECK(lata_kcache_format(2u) == NULL,
          "a format this loader does not model is refused, not guessed");

    /* The rebase value: target is an offset from the image base. */
    CHECK(f8 != NULL &&
              lata_kcache_rebase_value(f8, ptr8(0x1000u, 0u, 0u), VM_TEXT) ==
                  VM_TEXT + 0x1000u,
          "the rebase value is vmin + target at slide 0");
    CHECK(f7 != NULL &&
              lata_kcache_rebase_value(
                  f7, (UINT64_C(0x2000) | (UINT64_C(1) << 63)), VM_TEXT) ==
                  VM_TEXT + 0x2000u,
          "a signed slot still yields its target");
}

static void check_walk(void)
{
    static Builder b;
    static LataKcache kc;
    static LataKcacheFixups it;
    LataKcacheFixup f;
    int count = 0;

    build_standard(&b, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1, "image for walk");
    CHECK(lata_kcache_fixups_begin(&it, &kc) == 1, "the fixup cursor opens");

    /* Slot 1: the page start, target 0x1000, next 8 (32 bytes on). */
    CHECK(lata_kcache_fixups_next(&it, &f) == 1, "the first slot is emitted");
    CHECK(f.seg == 1u && f.format == LATA_KCACHE_PTR_64_KERNEL_CACHE,
          "the slot names its segment and format");
    CHECK(f.fileoff == OFF_DATA + 0x100u, "the first slot is the page start");
    CHECK(f.vmaddr == VM_DATA + 0x100u, "the slot's vmaddr is resolved");
    CHECK(f.next == 8u && f.auth == 0u, "the first slot's fields decode");
    CHECK(lata_kcache_rebase_value(lata_kcache_format(f.format), f.raw,
                                  kc.vmin) == kc.vmin + 0x1000u,
          "the first slot rebases");
    count++;

    /* Slot 2: 8 * 4 bytes later, auth set. */
    CHECK(lata_kcache_fixups_next(&it, &f) == 1, "the second slot is emitted");
    CHECK(f.fileoff == OFF_DATA + 0x120u, "the chain advanced by next * unit");
    CHECK(f.next == 4u && f.auth == 1u, "the second slot is signed");
    count++;

    /* Slot 3: the chain ends. */
    CHECK(lata_kcache_fixups_next(&it, &f) == 1, "the third slot is emitted");
    CHECK(f.fileoff == OFF_DATA + 0x130u && f.next == 0u,
          "the chain's last slot");
    count++;

    CHECK(lata_kcache_fixups_next(&it, &f) == 0, "the walk ends cleanly");
    CHECK(count == 3, "exactly three slots exist");

    /* The structural guard agrees with the walk. */
    CHECK(lata_kcache_chains_valid(&kc) == 0, "the chains validate");

    /* The other page has no chain: a page marker of NONE is skipped. */
    CHECK(lata_kcache_fixups_begin(&it, &kc) == 1, "the cursor reopens");
    {
        int n = 0;

        while (lata_kcache_fixups_next(&it, &f) == 1) {
            n++;
        }
        CHECK(n == 3, "a second pass walks the same three slots");
    }
}

static void check_multi(void)
{
    /* A page whose marker is START_MULTI: the value indexes page_start[],
     * the first word there is the count, then the chain starts. */
    static Builder b;
    static LataKcache kc;
    static LataKcacheFixups it;
    LataKcacheFixup f;
    uint32_t fix_off = OFF_ENTRY;
    uint32_t starts = fix_off + 28u;
    uint32_t seg1 = starts + 4u + 8u;
    uint32_t page_start = seg1 + 22u;
    uint32_t multi_index = 2u * 2u;   /* after two page markers, in u16 units */

    begin_image(&b, 0x0cu);
    add_segment(&b, "__TEXT", VM_TEXT, OFF_TEXT, SEG_SIZE);
    add_segment(&b, "__DATA_CONST", VM_DATA, OFF_DATA, SEG_SIZE);
    add_fixups_command(&b, fix_off, 28u + 4u + 8u + 22u + 16u);
    finish_header(&b, 0x0cu);

    put32(fix_off + 4u, 28u);
    put32(starts, 2u);
    put32(starts + 4u, 0u);
    put32(starts + 8u, seg1 - fix_off);
    put32(seg1, 22u + 16u);
    put16(seg1 + 4u, SEG_SIZE);
    put16(seg1 + 6u, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    put64(seg1 + 8u, OFF_DATA);
    put16(seg1 + 20u, 2u);
    /* page 0: MULTI; page 1: NONE. */
    put16(page_start + 0u,
          LATA_KCACHE_CHAINED_PTR_START_MULTI | multi_index);
    put16(page_start + 2u, LATA_KCACHE_CHAINED_PTR_START_NONE);
    /* The overflow list lives at page_start[multi_index], so the byte
     * offset is multi_index * 2. */
    put16(page_start + multi_index * 2u, 2u);          /* count */
    put16(page_start + multi_index * 2u + 2u, 0x200u); /* two chains */
    put16(page_start + multi_index * 2u + 4u, 0x300u);
    put64(OFF_DATA + 0x200u, ptr8(0x4000u, 0u, 0u));
    put64(OFF_DATA + 0x300u, ptr8(0x5000u, 0u, 0u));

    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1,
          "the multi-start image parses");
    CHECK(lata_kcache_fixups_begin(&it, &kc) == 1, "the cursor opens");
    CHECK(lata_kcache_fixups_next(&it, &f) == 1 && f.fileoff ==
                  OFF_DATA + 0x200u,
          "the first overflow chain is walked");
    CHECK(lata_kcache_fixups_next(&it, &f) == 1 && f.fileoff ==
                  OFF_DATA + 0x300u,
          "the second overflow chain is walked");
    CHECK(lata_kcache_fixups_next(&it, &f) == 0, "the overflow list ends");
}

static void check_refusals(void)
{
    static Builder b;
    static LataKcache kc;

    /* Not a Mach-O. */
    memset(image, 0, sizeof(image));
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 0,
          "a zeroed image is refused");
    CHECK(lata_kcache_parse(&kc, image, 8) == 0, "a short image is refused");

    /* A load command that runs past the end. */
    build_standard(&b, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    put32(20, 0xffffu);
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 0,
          "a load command past the end is refused");

    /* An unmodelled pointer format: the walk must refuse, not guess. */
    build_standard(&b, 2u);   /* DYLD_CHAINED_PTR_64 */
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1,
          "an image with an unmodelled format still parses");
    CHECK(lata_kcache_chains_valid(&kc) == -1,
          "an unmodelled pointer format fails validation");

    /* A chain that leaves its page: what a wrong `next` unit looks like. */
    build_standard(&b, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    put64(OFF_DATA + 0x100u, ptr8(0x1000u, 0x3ffu, 0u));  /* jumps far ahead */
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1,
          "the over-running image parses");
    CHECK(lata_kcache_chains_valid(&kc) == -1,
          "a chain that leaves its page is caught");

    /* A segment with no chained fixups at all is valid (old-style image). */
    build_standard(&b, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    put32(OFF_ENTRY + 12u, 0u);   /* datasize 0 */
    /* The command still points at the data, so drop the size only. */
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1,
          "an image without fixups parses");

    /* MH_EXECUTE (the SPTM/TXM shape) is accepted too. */
    build_standard(&b, LATA_KCACHE_PTR_64_KERNEL_CACHE);
    finish_header(&b, 0x2u);
    CHECK(lata_kcache_parse(&kc, image, sizeof(image)) == 1 &&
              kc.filetype == LATA_KCACHE_MH_EXECUTE,
          "an MH_EXECUTE monitor image parses");
}

int main(void)
{
    check_parse();
    check_formats();
    check_walk();
    check_multi();
    check_refusals();

    printf("lata_kcache: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
