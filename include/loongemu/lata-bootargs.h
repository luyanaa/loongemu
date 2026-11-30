/*
 * The Apple arm64 boot_args structure, the contract a Darwin/iOS/macOS kernel
 * is entered with: x0 = entry mode (0 on the boot CPU), x1 = a pointer to
 * this structure, x2 = the SPTM handoff (left NULL for the vmapple-style
 * contract this builder serves).
 *
 * Unlike the Linux arm64 Image protocol (x0 = DTB), Darwin reads the device
 * tree *through* boot_args, and it dereferences `device_tree` immediately
 * after a range check -- it has to be a guest virtual address, not a
 * physical one.  On the identity-mapped early path the two coincide; a board
 * that maps the tree elsewhere must pass the VA.
 *
 * Field offsets are the ones measured on real hardware (Snapintosh,
 * docs/BOOT-CHAIN.md: an Apple 26A428 kernel memcpy's 0x358 bytes from the
 * handoff and copies 0x480 bytes of boot_args; Stela, boot_args.rs, encodes
 * the same layout for 26A434). They are asserted below, so a compiler that
 * would pad this struct differently fails the build rather than the boot.
 */
#ifndef LOONGEMU_LATA_BOOTARGS_H
#define LOONGEMU_LATA_BOOTARGS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the kernel copies in; the struct is exactly this size. */
#define LATA_BOOTARGS_SIZE 0x480u
#define LATA_BOOTARGS_COMMAND_LINE 1024u
/* The revision/version pair this builder writes.  It is per-kernel: the
 * Snapintosh measurements for the macOS 27 kernel read 1/2, Stela's bundle
 * for 26A434 writes 3/2.  A board that meets another pair overrides it with
 * lata_bootargs_set_revision(). */
#define LATA_BOOTARGS_REVISION 1u
#define LATA_BOOTARGS_VERSION 2u

/* boot_video, 0x28..0x58.  v_baseAddr is a PHYSICAL address: the kernel
 * maps it itself.  display = 0 asks for text mode -- the graphics path
 * defers the first pixel until after interrupt enable and a thread switch,
 * which is the last thing a bring-up wants. */
typedef struct LataBootArgsVideo {
    uint64_t base_addr;    /* 0x28 */
    uint32_t display;      /* 0x30 */
    uint32_t row_bytes;    /* 0x34 */
    uint32_t width;        /* 0x38 */
    uint32_t height;       /* 0x3c */
    uint32_t depth;        /* 0x40 */
    uint32_t reserved[5];  /* 0x44..0x57 */
} LataBootArgsVideo;

typedef struct LataBootArgs {
    uint16_t revision;            /* 0x00 */
    uint16_t version;             /* 0x02 */
    uint32_t reserved0;           /* 0x04 */
    uint64_t virt_base;           /* 0x08: the kernel's virtual base */
    uint64_t phys_base;           /* 0x10: the kernel's physical base */
    uint64_t mem_size;            /* 0x18: DRAM the kernel may manage */
    uint64_t top_of_kernel_data;  /* 0x20: end of the loaded kernel image */
    LataBootArgsVideo video;      /* 0x28 */
    uint32_t machine_type;        /* 0x58: 0 on Apple ARM */
    uint32_t reserved1;           /* 0x5c */
    uint64_t device_tree;         /* 0x60: VA the kernel dereferences */
    uint32_t device_tree_length;  /* 0x68 */
    char command_line[LATA_BOOTARGS_COMMAND_LINE];  /* 0x6c */
    /* 0x46c: the classic struct puts bootFlags here; the measured Apple
     * kernel reads it at 0x470, one word later.  The measurement wins. */
    uint32_t reserved2;           /* 0x46c */
    uint32_t boot_flags;          /* 0x470 */
    uint32_t reserved3;           /* 0x474 */
    uint32_t mem_size_actual;     /* 0x478: what the platform really has */
    uint32_t reserved4;           /* 0x47c */
} LataBootArgs;

_Static_assert(sizeof(LataBootArgs) == LATA_BOOTARGS_SIZE,
               "boot_args must be the 1152 bytes the kernel copies");
_Static_assert(offsetof(LataBootArgs, virt_base) == 0x08, "virt_base");
_Static_assert(offsetof(LataBootArgs, phys_base) == 0x10, "phys_base");
_Static_assert(offsetof(LataBootArgs, mem_size) == 0x18, "mem_size");
_Static_assert(offsetof(LataBootArgs, top_of_kernel_data) == 0x20,
               "top_of_kernel_data");
_Static_assert(offsetof(LataBootArgs, video) == 0x28, "Video");
_Static_assert(offsetof(LataBootArgs, machine_type) == 0x58, "machineType");
_Static_assert(offsetof(LataBootArgs, device_tree) == 0x60, "deviceTreeP");
_Static_assert(offsetof(LataBootArgs, device_tree_length) == 0x68,
               "deviceTreeLength");
_Static_assert(offsetof(LataBootArgs, command_line) == 0x6c, "CommandLine");
_Static_assert(offsetof(LataBootArgs, boot_flags) == 0x470, "bootFlags");
_Static_assert(offsetof(LataBootArgs, mem_size_actual) == 0x478,
               "memSizeActual");
_Static_assert(sizeof(LataBootArgsVideo) == 0x30, "boot_video is 48 bytes");

/*
 * Fill `args` for a boot: revision/version set, the video block zeroed in
 * text mode, the command line empty.  `device_tree` is the VA of the built
 * DT and `device_tree_length` its totalsize.
 */
void lata_bootargs_init(LataBootArgs *args, uint64_t virt_base,
                        uint64_t phys_base, uint64_t mem_size,
                        uint64_t top_of_kernel_data, uint64_t device_tree,
                        uint32_t device_tree_length);

/*
 * Copy a command line, truncating to what fits with the NUL.  Returns 0 when
 * the line had to be truncated, 1 when it fitted -- the kernel never sees a
 * length, so a silent truncation is the one failure mode worth reporting.
 */
int lata_bootargs_set_command_line(LataBootArgs *args, const char *line);

/* Override the per-kernel revision/version pair. */
void lata_bootargs_set_revision(LataBootArgs *args, uint16_t revision,
                                uint16_t version);

/* Point the video block at a linear framebuffer (a physical address). */
void lata_bootargs_set_video(LataBootArgs *args, uint64_t phys_addr,
                             uint32_t width, uint32_t height,
                             uint32_t row_bytes, uint32_t depth);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_BOOTARGS_H */
