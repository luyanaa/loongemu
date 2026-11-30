/*
 * The vmapple boot contract: the Apple boot_args layout and the device tree
 * shape the kernel reads before it can reach its own console.
 *
 * Two kinds of checks: the struct offsets (which are the whole point of
 * boot_args -- the kernel copies a fixed 1152 bytes and reads fixed
 * offsets), and a structural walk of the tree this builder emits, node by
 * node, asserting the shapes Snapintosh measured as panics when absent.
 * The tree is also written to build/lata_vmapple.dtb so `make
 * test-lata-vmapple` can hand it to a real dtc.
 */
#include <stdio.h>
#include <string.h>

#include "loongemu/lata-bootargs.h"
#include "loongemu/lata-vmapple.h"

static int checks;
static int failures;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("lata_vmapple: FAIL %s\n", msg);                          \
        }                                                                    \
    } while (0)

/* ---- boot_args --------------------------------------------------------- */

static void check_bootargs(void)
{
    LataBootArgs args;
    char line[LATA_BOOTARGS_COMMAND_LINE + 16];

    CHECK(sizeof(LataBootArgs) == 0x480u, "boot_args is 1152 bytes");
    CHECK(offsetof(LataBootArgs, virt_base) == 0x08u, "virtBase at 0x08");
    CHECK(offsetof(LataBootArgs, phys_base) == 0x10u, "physBase at 0x10");
    CHECK(offsetof(LataBootArgs, video) == 0x28u, "Video at 0x28");
    CHECK(offsetof(LataBootArgs, machine_type) == 0x58u,
          "machineType at 0x58");
    CHECK(offsetof(LataBootArgs, device_tree) == 0x60u,
          "deviceTreeP at 0x60");
    CHECK(offsetof(LataBootArgs, device_tree_length) == 0x68u,
          "deviceTreeLength at 0x68");
    CHECK(offsetof(LataBootArgs, command_line) == 0x6cu,
          "CommandLine at 0x6c");
    CHECK(offsetof(LataBootArgs, boot_flags) == 0x470u, "bootFlags at 0x470");
    CHECK(offsetof(LataBootArgs, mem_size_actual) == 0x478u,
          "memSizeActual at 0x478");

    memset(&args, 0xa5, sizeof(args));
    lata_bootargs_init(&args, UINT64_C(0xfffffe0000000000),
                       UINT64_C(0xd9e00000), UINT64_C(0x40000000),
                       UINT64_C(0xd9e00000) + 0x2000000u,
                       UINT64_C(0x80000000), 0x1234u);
    CHECK(args.revision == LATA_BOOTARGS_REVISION &&
              args.version == LATA_BOOTARGS_VERSION,
          "init sets the revision/version pair");
    CHECK(args.virt_base == UINT64_C(0xfffffe0000000000),
          "init stores the virtual base");
    CHECK(args.phys_base == UINT64_C(0xd9e00000), "init stores the phys base");
    CHECK(args.mem_size == UINT64_C(0x40000000), "init stores the memory size");
    CHECK(args.mem_size_actual == UINT64_C(0x40000000),
          "memSizeActual mirrors the size");
    CHECK(args.device_tree == UINT64_C(0x80000000) &&
              args.device_tree_length == 0x1234u,
          "init stores the tree pointer and length");
    CHECK(args.command_line[0] == '\0', "the command line starts empty");
    CHECK(args.video.display == 0u, "text mode by default");
    CHECK(args.machine_type == 0u, "machineType is 0 on Apple ARM");
    CHECK(args.boot_flags == 0u, "bootFlags start clear");

    /* The video block is 48 bytes and starts at 0x28. */
    lata_bootargs_set_video(&args, UINT64_C(0x80000000), 1920u, 1080u, 7680u,
                            32u);
    CHECK(args.video.base_addr == UINT64_C(0x80000000),
          "the framebuffer address is physical");
    CHECK(args.video.display == 1u, "a bound framebuffer switches to video");
    CHECK(args.video.row_bytes == 7680u && args.video.depth == 32u,
          "the video geometry is stored");

    /* Command lines: exact fit, truncation, and the report for each. */
    memset(line, 'x', sizeof(line));
    line[LATA_BOOTARGS_COMMAND_LINE - 1u] = '\0';
    CHECK(lata_bootargs_set_command_line(&args, line) == 1,
          "a 1023-byte line fits and says so");
    CHECK(strlen(args.command_line) == LATA_BOOTARGS_COMMAND_LINE - 1u,
          "the line is stored whole");
    memset(line, 'y', sizeof(line));
    line[LATA_BOOTARGS_COMMAND_LINE + 8u] = '\0';
    CHECK(lata_bootargs_set_command_line(&args, line) == 0,
          "an over-long line reports truncation");
    CHECK(strlen(args.command_line) == LATA_BOOTARGS_COMMAND_LINE - 1u,
          "the truncated line keeps the NUL");
    CHECK(lata_bootargs_set_command_line(&args, NULL) == 1 &&
              args.command_line[0] == '\0',
          "a NULL line clears the command line");

    lata_bootargs_set_revision(&args, 3u, 2u);
    CHECK(args.revision == 3u && args.version == 2u,
          "the revision pair is per-kernel and overridable");
}

/* ---- a small FDT reader, the writer's inverse -------------------------- */

typedef struct FdtView {
    const uint8_t *buf;
    uint32_t size;
    uint32_t struct_off;
    uint32_t strings_off;
    uint32_t strings_len;
} FdtView;

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int fdt_open(FdtView *v, const uint8_t *buf, uint32_t size)
{
    if (size < 40u || be32(buf) != 0xd00dfeedu) {
        return 0;
    }
    if (be32(buf + 4) != size) {
        return 0;
    }
    v->buf = buf;
    v->size = size;
    v->struct_off = be32(buf + 8);
    v->strings_off = be32(buf + 12);
    v->strings_len = be32(buf + 32);
    return v->struct_off < size;
}

/* Append a node name to the path; the root's empty name leaves "/". */
static void path_push(char *path, size_t cap, const char *name)
{
    size_t len = strlen(path);

    if (name[0] == '\0') {
        return; /* the root */
    }
    if (len + 1u + strlen(name) + 1u > cap) {
        return;
    }
    if (len == 0u) {
        path[len++] = '/';
        path[len] = '\0';
    }
    if (path[len - 1u] != '/') {
        path[len++] = '/';
        path[len] = '\0';
    }
    strncat(path, name, cap - strlen(path) - 1u);
}

static void path_pop(char *path, const char *name)
{
    size_t len = strlen(path);
    size_t nlen = strlen(name);

    if (name[0] == '\0' || len < nlen) {
        return;
    }
    if (len >= nlen + 1u && path[len - nlen - 1u] == '/') {
        path[len - nlen - 1u] = '\0';
    } else {
        path[len - nlen] = '\0';
    }
}

/* Walk the struct block; `fn` sees every property with its full path. */
typedef void (*PropFn)(void *opaque, const char *path, const char *name,
                       const uint8_t *data, uint32_t len);

static void fdt_walk(const FdtView *v, PropFn fn, void *opaque)
{
    uint32_t off = v->struct_off;
    char path[128] = "/";
    char names[64][32];      /* the node stack, for path_pop */
    uint32_t depth = 0;

    while (off + 4u <= v->size) {
        uint32_t token = be32(v->buf + off);

        off += 4u;
        if (token == 1u) {              /* BEGIN_NODE */
            const char *name = (const char *)(v->buf + off);
            size_t len = strlen(name) + 1u;

            if (depth < 64u) {
                strncpy(names[depth], name, sizeof(names[0]) - 1u);
                names[depth][sizeof(names[0]) - 1u] = '\0';
            }
            path_push(path, sizeof(path), name);
            depth++;
            off += (uint32_t)(len + 3u) & ~3u;
        } else if (token == 2u) {       /* END_NODE */
            if (depth > 0u) {
                depth--;
                path_pop(path, names[depth]);
            }
        } else if (token == 3u) {       /* PROP */
            uint32_t len = be32(v->buf + off);
            uint32_t nameoff = be32(v->buf + off + 4u);
            const char *name = (const char *)(v->buf + v->strings_off +
                                              nameoff);

            off += 8u;
            if (fn != NULL && v->strings_off + nameoff < v->size) {
                fn(opaque, path, name, v->buf + off, len);
            }
            off += (len + 3u) & ~3u;
        } else if (token == 4u) {       /* NOP */
            continue;
        } else {                        /* END */
            return;
        }
    }
}

typedef struct Found {
    const char *path;
    const char *name;
    const uint8_t *data;
    uint32_t len;
    int count;
    int first_only;
} Found;

static void found_prop(void *opaque, const char *path, const char *name,
                       const uint8_t *data, uint32_t len)
{
    Found *f = opaque;

    if (strcmp(path, f->path) != 0 || strcmp(name, f->name) != 0) {
        return;
    }
    if (f->count == 0 || !f->first_only) {
        f->data = data;
        f->len = len;
    }
    f->count++;
}

static const uint8_t *find_prop(const FdtView *v, const char *path,
                                const char *name, uint32_t *len)
{
    Found f = { path, name, NULL, 0, 0, 1 };

    fdt_walk(v, found_prop, &f);
    if (len != NULL) {
        *len = f.len;
    }
    return f.count > 0 ? f.data : NULL;
}

static int child_count(const FdtView *v, const char *path)
{
    /* A second, simpler walk: track the depth at which `path` sits and
     * count BEGIN_NODEs one level below it. */
    uint32_t off = v->struct_off;
    char cur[128] = "/";
    char names[64][32];
    uint32_t depth = 0;
    uint32_t target_depth = 0;
    int found_target = 0;
    int count = 0;

    while (off + 4u <= v->size) {
        uint32_t token = be32(v->buf + off);

        off += 4u;
        if (token == 1u) {
            const char *name = (const char *)(v->buf + off);
            size_t len = strlen(name) + 1u;

            if (depth < 64u) {
                strncpy(names[depth], name, sizeof(names[0]) - 1u);
                names[depth][sizeof(names[0]) - 1u] = '\0';
            }
            path_push(cur, sizeof(cur), name);
            if (found_target && depth == target_depth) {
                count++;
            }
            if (!found_target && strcmp(cur, path) == 0) {
                found_target = 1;
                target_depth = depth + 1u;
            }
            depth++;
            off += (uint32_t)(len + 3u) & ~3u;
        } else if (token == 2u) {
            if (depth > 0u) {
                depth--;
                path_pop(cur, names[depth]);
                if (found_target && depth < target_depth) {
                    /* Left the target subtree: stop counting. */
                    return count;
                }
            }
        } else if (token == 3u) {
            uint32_t len = be32(v->buf + off);

            off += 8u + ((len + 3u) & ~3u);
        } else if (token == 4u) {
            continue;
        } else {
            return count;
        }
    }
    return count;
}

static void check_dt(void)
{
    static const LataVmappleConfig cfg0 = {
        "loongemu,vmapple", "LoongEMU LATA vmapple machine",
        UINT64_C(0x8000000000), UINT64_C(0x40000000), /* dram base/size */
        4u, 0u,                                       /* ncpu, boot_cpu */
        24000000u,                                    /* timebase */
        UINT64_C(0x20000000), 0x4000u, 7u,            /* uart base/size/irq */
        UINT64_C(0x100000), 0x8000u,                  /* aic base/size */
        UINT64_C(0x210000), 0x1000u                   /* wdt base/size */
    };
    static uint8_t dtb[8192];
    uint32_t size = 0;

    CHECK(lata_vmapple_build_dt(&cfg0, dtb, sizeof(dtb), &size),
          "the vmapple tree builds");
    {
        FdtView view;

        CHECK(fdt_open(&view, dtb, size), "the built tree parses as FDT");

        {
            const uint8_t *p = find_prop(&view, "/", "clock-frequency", NULL);

            CHECK(p != NULL && be32(p) == 24000000u,
                  "/clock-frequency is the timebase (zero here is a panic)");
        }
        {
            const uint8_t *p = find_prop(&view, "/chosen", "dram-base", NULL);

            CHECK(p != NULL && be32(p) == 0x80u && be32(p + 4) == 0u,
                  "/chosen/dram-base is the DRAM base as two cells");
        }
        {
            const uint8_t *p = find_prop(&view, "/chosen", "dram-size", NULL);

            CHECK(p != NULL && be32(p + 4) == 0x40000000u,
                  "/chosen/dram-size is the DRAM size");
        }
        CHECK(find_prop(&view, "/", "#address-cells", NULL) != NULL,
              "the root declares #address-cells");
        CHECK(child_count(&view, "/cpus") == 4, "/cpus has one node per CPU");
        {
            const uint8_t *p = find_prop(&view, "/cpus/cpu@0", "state", NULL);

            CHECK(p != NULL && strcmp((const char *)p, "running") == 0,
                  "the boot CPU is running");
        }
        {
            const uint8_t *p = find_prop(&view, "/cpus/cpu@1", "state", NULL);

            CHECK(p != NULL && strcmp((const char *)p, "waiting") == 0,
                  "the second CPU is waiting");
        }
        {
            const uint8_t *p = find_prop(&view, "/cpus/cpu@0",
                                         "timebase-frequency", NULL);

            CHECK(p != NULL && be32(p) == 24000000u,
                  "the boot CPU carries the timebase frequency");
        }
        CHECK(find_prop(&view, "/memory@8000000000", "device_type", NULL) !=
                  NULL,
              "the DRAM bank is a memory node");
        {
            const uint8_t *p = find_prop(&view, "/memory@8000000000", "reg",
                                         NULL);

            CHECK(p != NULL && be32(p) == 0x80u && be32(p + 12) == 0x40000000u,
                  "the memory reg names the DRAM window");
        }
        CHECK(child_count(&view, "/arm-io") == 3,
              "/arm-io carries the aic, the console and the watchdog");
        {
            const uint8_t *p = find_prop(&view, "/arm-io/aic@100000", "compatible",
                                         NULL);

            CHECK(p != NULL && strcmp((const char *)p, "apple,aic") == 0,
                  "the interrupt controller is an AIC, not a GIC");
        }
        {
            const uint8_t *p = find_prop(&view, "/arm-io/dockchannel-uart@20000000",
                                         "interrupt-parent", NULL);

            CHECK(p != NULL && be32(p) == LATA_VMAPPLE_AIC_PHANDLE,
                  "the console routes through the AIC");
        }
        CHECK(find_prop(&view, "/arm-io/wdt@210000", "compatible", NULL) != NULL,
              "the watchdog window is described");
    }

    /* A board with no console model must not claim the window. */
    {
        LataVmappleConfig quiet = cfg0;

        quiet.uart_base = 0u;
        CHECK(lata_vmapple_build_dt(&quiet, dtb, sizeof(dtb), &size),
              "a board without a console model still builds");
        {
            FdtView view;

            CHECK(fdt_open(&view, dtb, size), "the quiet tree parses");
            CHECK(find_prop(&view, "/arm-io/dockchannel-uart@0", "reg",
                            NULL) == NULL &&
                      child_count(&view, "/arm-io") == 2,
                  "an unmodelled console window is left out, not faked");
        }
    }

    /* The configurations that are a guest-side panic are refused. */
    {
        LataVmappleConfig bad = cfg0;

        bad.timebase_hz = 0u;
        CHECK(!lata_vmapple_build_dt(&bad, dtb, sizeof(dtb), &size),
              "a zero timebase is refused");
        bad = cfg0;
        bad.ncpu = 0u;
        CHECK(!lata_vmapple_build_dt(&bad, dtb, sizeof(dtb), &size),
              "no CPU at all is refused");
        bad = cfg0;
        bad.boot_cpu = 4u;
        CHECK(!lata_vmapple_build_dt(&bad, dtb, sizeof(dtb), &size),
              "a boot CPU past the last one is refused");
        bad = cfg0;
        bad.dram_base = 0u;
        CHECK(!lata_vmapple_build_dt(&bad, dtb, sizeof(dtb), &size),
              "an absent DRAM base is refused");
        CHECK(!lata_vmapple_build_dt(&cfg0, dtb, 64u, &size),
              "a too-small buffer is refused");
    }

    /* Leave the tree on disk for the dtc step in `make test-lata-vmapple`. */
    if (lata_vmapple_build_dt(&cfg0, dtb, sizeof(dtb), &size)) {
        FILE *f = fopen("build/lata_vmapple.dtb", "wb");

        if (f != NULL) {
            if (fwrite(dtb, 1, size, f) != size) {
                failures++;
                printf("lata_vmapple: FAIL could not write the dtb\n");
            }
            fclose(f);
        }
    }
}

int main(void)
{
    check_bootargs();
    check_dt();

    printf("lata_vmapple: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
