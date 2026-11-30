/*
 * ARMv8-A Stage-1 page-table walker (4/16/64 KiB granule, 48-bit VA; the
 * granule is read from TCR's TG0/TG1, each half using its own encoding).
 *
 * Same role as the x86-64 walker in latx-x86-paging.h: turn a guest virtual
 * address into a guest physical address through the guest's own tables, and
 * report the leaf permissions and the fault the hardware would raise.  The
 * translator's memory path is direct mapped, so without this a guest page
 * marked read-only is still writable and an unmapped page is still reachable.
 *
 * Nothing here installs mappings, touches a TLB, or injects an exception: a
 * caller that wants shadow paging uses the translation to build its own entry,
 * and one that wants to deliver a fault uses the result directly.
 *
 * Table memory is read through latx_platform_phys_read(), so a board can put
 * guest RAM anywhere.
 */
#ifndef LOONGEMU_ARM64_PAGING_H
#define LOONGEMU_ARM64_PAGING_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Access being attempted; the bits mirror the ESR fault status for W/R. */
#define ARM64_ACCESS_READ  (1u << 0)
#define ARM64_ACCESS_WRITE (1u << 1)
#define ARM64_ACCESS_EXEC  (1u << 2)
#define ARM64_ACCESS_USER  (1u << 3)   /* EL0 */

typedef enum Arm64WalkResult {
    ARM64_WALK_OK = 0,
    ARM64_WALK_NOT_PRESENT,   /* invalid descriptor: translation fault */
    ARM64_WALK_PROTECTION,    /* valid, but AP/XN/PXN deny this access */
    ARM64_WALK_ADDRESS_SIZE,  /* bits above the regime's size: size fault */
    ARM64_WALK_RESERVED,      /* malformed: bad block/page size or attribute */
    ARM64_WALK_UNSUPPORTED,   /* MMU off, or a disabled table walk */
} Arm64WalkResult;

/*
 * Guest-physical memory access.  A callback, not a direct call into the board:
 * that is what makes the walker testable on the host, and it keeps the board's
 * choice of RAM placement out of here.
 */
typedef struct Arm64PagingMemory {
    void *opaque;
    /* Read one aligned guest-physical 64-bit descriptor. */
    int (*read_u64)(void *opaque, uint64_t guest_physical_address,
                    uint64_t *value);
} Arm64PagingMemory;

typedef struct Arm64Translation {
    uint64_t pa;         /* guest physical address of the access */
    uint64_t desc;       /* the leaf descriptor that produced it */
    uint32_t page_bits;  /* 12, 14, 16, or a block size */
    uint32_t level;      /* the architectural level the walk stopped at */
    uint32_t perm;       /* effective R/W/X rights, using the access-mask bits */
    uint32_t el0_perm;   /* R/W the mapping grants EL0 (PAN's input) */
} Arm64Translation;

/*
 * Walk one address.
 *
 * `ttbr` is the base register for the half of the address space the VA lives
 * in (TTBR0_EL1 below 2^48/2, TTBR1_EL1 above), selected exactly as the
 * hardware does: bit 55 of the VA.  `tcr` supplies T0SZ/T1SZ, TG0/TG1, EPD,
 * and HPD0/HPD1; HPD disables hierarchical table-descriptor attributes for
 * the selected half.
 *
 * Returns ARM64_WALK_UNSUPPORTED when the configuration is one this walker
 * does not model (MMU disabled, or a disabled table walk for this half);
 * every other result names a real outcome.
 */
Arm64WalkResult arm64_walk(const Arm64PagingMemory *memory,
                           uint64_t ttbr0, uint64_t ttbr1, uint64_t tcr,
                           uint64_t va, uint32_t access,
                           Arm64Translation *out);

/*
 * As arm64_walk(), but with SCTLR_EL1 supplied so WXN can be honoured.
 * Models the EL1&0 Direct-permission rules in Arm DDI 0487: AP/APTable,
 * PXN/UXN and table restrictions, AF, and WXN. Effective UnprivWrite also
 * removes PrivExecute, independent of WXN. PAN and indirect permissions are
 * outside this API's model.
 * arm64_walk() passes zero, so its compatibility behavior assumes WXN clear.
 */
Arm64WalkResult arm64_walk_ex(const Arm64PagingMemory *memory,
                              uint64_t ttbr0, uint64_t ttbr1, uint64_t tcr,
                              uint64_t sctlr, uint64_t va, uint32_t access,
                              Arm64Translation *out);

/*
 * The ESR_EL1 ISS this walk outcome raises (DDI 0487, D8.5, long
 * descriptor): `level` is the architectural level the walk stopped at,
 * from the translation the caller passed in -- on a fault it names the
 * level of the descriptor being read, or the start level for a size
 * fault; on OK it is the leaf's level.  An invalid descriptor raises a
 * translation fault at its level (same DFSC as not-present); a size
 * fault is its own DFSC class.  0 for OK and for UNSUPPORTED (no walk
 * happens there; the caller's MMU-off path does not fault).
 */
uint32_t arm64_fault_status(Arm64WalkResult result, uint32_t access,
                            uint32_t level);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_ARM64_PAGING_H */
