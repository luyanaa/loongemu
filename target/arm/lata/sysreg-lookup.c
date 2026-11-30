/*
 * LATA sysreg lookup: the encoding-key table for the system registers the
 * LATA-local sysreg table (translate-a64.c: lata_local_sysreg) serves, plus
 * the strong cp-reg helper implementations behind the emitted helper calls.
 *
 * Why a strong lookup: the emitted MSR path (la_ri == NULL, the bare build)
 * calls helper_lookup_cp_reg(env, key) and hands its result to
 * helper_set_cp_reg64. The weak stubs in runtime.c return garbage there,
 * so a register registered only in the translator table could never be
 * written through a real guest MSR. This file owns both directions.
 *
 * Side effects (SoftTLB invalidation on SCTLR/TCR/TTBR/MAIR writes, TLBI
 * routing, the generic timer's live counter) hang off two weak hooks the
 * machine layer (src/lata_mmu.c) overrides. Without a machine - the ISA
 * image - the field registers behave exactly as plain env fields and the
 * side-effect registers read zero.
 */
#include "qemu/osdep.h"
#include "target/arm/cpu.h"
#include "cpregs.h"

#define LATA_WEAK __attribute__((weak))

/* Same XOR form as ENCODE_AA64_CP_REG (target/arm/tcg/translate.h). */
#define LATA_SYS_KEY(op0, op1, crn, crm, op2)                         \
    ((int)(0) ^ ((crn) << 14) ^ ((crm) << 7) ^ ((op0) << 20) ^        \
     ((op1) << 11) ^ ((op2) << 17))

typedef struct LataSysRegEntry {
    int key;
    const char *name;
    int fieldoffset; /* < 0: a side-effect register, no field of its own */
} LataSysRegEntry;

static const LataSysRegEntry g_sysreg_table[] = {
    { LATA_SYS_KEY(3, 0, 1, 0, 0), "SCTLR_EL1",
      (int)offsetof(CPUARMState, sctlr_el1) },
    { LATA_SYS_KEY(3, 0, 2, 0, 0), "TTBR0_EL1",
      (int)offsetof(CPUARMState, ttbr0_el1) },
    { LATA_SYS_KEY(3, 0, 2, 0, 1), "TTBR1_EL1",
      (int)offsetof(CPUARMState, ttbr1_el1) },
    { LATA_SYS_KEY(3, 0, 2, 0, 2), "TCR_EL1",
      (int)offsetof(CPUARMState, tcr_el1) },
    { LATA_SYS_KEY(3, 0, 10, 2, 0), "MAIR_EL1",
      (int)offsetof(CPUARMState, mair_el1) },
    /* TLBI encodings decode with op0 = 1 (SYS class, bits 20:19 = 01). */
    { LATA_SYS_KEY(1, 0, 8, 7, 0), "TLBI_VMALLE1", -1 },
    { LATA_SYS_KEY(1, 0, 8, 7, 1), "TLBI_VAE1", -1 },
    { LATA_SYS_KEY(1, 0, 8, 7, 2), "TLBI_ASIDE1", -1 },
    { LATA_SYS_KEY(1, 0, 8, 7, 3), "TLBI_VAAE1", -1 },
    { LATA_SYS_KEY(1, 0, 8, 3, 0), "TLBI_VMALLE1IS", -1 },
    { LATA_SYS_KEY(1, 0, 8, 3, 1), "TLBI_VAE1IS", -1 },
    { LATA_SYS_KEY(1, 0, 8, 3, 2), "TLBI_ASIDE1IS", -1 },
    { LATA_SYS_KEY(1, 0, 8, 3, 3), "TLBI_VAAE1IS", -1 },
    /* Generic timer: the counter is live, CTL/TVAL/CVAL have side effects. */
    { LATA_SYS_KEY(3, 3, 14, 0, 0), "CNTFRQ_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 0, 1), "CNTPCT_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 0, 2), "CNTVCT_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 2, 0), "CNTP_TVAL_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 2, 1), "CNTP_CTL_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 2, 2), "CNTP_CVAL_EL0", -1 },
    /* Cache maintenance (op0=1 class; Rt carries the VA, IALLU ignores it). */
    { LATA_SYS_KEY(1, 3, 7, 4, 1), "DC_ZVA", -1 },
    { LATA_SYS_KEY(1, 3, 7, 5, 1), "IC_IVAU", -1 },
    { LATA_SYS_KEY(1, 0, 7, 5, 0), "IC_IALLU", -1 },
    { LATA_SYS_KEY(1, 3, 7, 10, 1), "DC_CVAC", -1 },
    { LATA_SYS_KEY(1, 3, 7, 10, 2), "DC_CVAP", -1 },
    { LATA_SYS_KEY(1, 3, 7, 11, 1), "DC_CVAU", -1 },
    { LATA_SYS_KEY(1, 3, 7, 14, 1), "DC_CIVAC", -1 },
    /* Cache geometry. */
    { LATA_SYS_KEY(3, 3, 0, 0, 1), "CTR_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 0, 0, 7), "DCZID_EL0", -1 },
};

/* Machine-layer side effects (weak no-ops without the machine). */
LATA_WEAK uint64_t lata_sysreg_read_hook(CPUARMState *env, const char *name)
{
    (void)env;
    (void)name;
    return 0;
}

LATA_WEAK void lata_sysreg_write_hook(CPUARMState *env, const char *name,
                                      uint64_t value)
{
    (void)env;
    (void)name;
    (void)value;
}

/* The translator calls this when its inline field path cannot serve the
 * register (readfn/writefn sentinel). Returns the reginfo the get/set
 * helpers dispatch on, or NULL for anything unregistered - which the
 * helpers treat as a no-op, never a garbage pointer. */
const ARMCPRegInfo *helper_lookup_cp_reg(CPUARMState *env, uint32_t key)
{
    static ARMCPRegInfo resolved;
    size_t i;

    (void)env;
    for (i = 0; i < sizeof(g_sysreg_table) / sizeof(g_sysreg_table[0]);
         i++) {
        if (g_sysreg_table[i].key == (int)key) {
            resolved.name = g_sysreg_table[i].name;
            resolved.type = 0;
            resolved.fieldoffset = g_sysreg_table[i].fieldoffset;
            resolved.resetvalue = 0;
            resolved.accessfn = NULL;
            resolved.fgt = false;
            resolved.readfn = NULL;
            resolved.writefn = NULL;
            return &resolved;
        }
    }
    return NULL;
}

uint64_t helper_get_cp_reg64(CPUARMState *env, const ARMCPRegInfo *ri)
{
    if (env == NULL || ri == NULL) {
        return 0;
    }
    if (ri->type & ARM_CP_NOP) {
        return 0;
    }
    if (ri->type & ARM_CP_CONST) {
        return ri->resetvalue;
    }
    if (ri->fieldoffset < 0) {
        /* A side-effect register: the hook decides (timer, TLBI read-as-0). */
        return lata_sysreg_read_hook(env, ri->name);
    }
    if (ri->fieldoffset == 0) {
        return 0; /* not a plain field and no hook claimed it */
    }
    return *(const uint64_t *)((const uint8_t *)env + ri->fieldoffset);
}

void helper_set_cp_reg64(CPUARMState *env, const ARMCPRegInfo *ri,
                         uint64_t value)
{
    if (env == NULL || ri == NULL) {
        return;
    }
    if (ri->type & (ARM_CP_NOP | ARM_CP_CONST)) {
        return; /* read-only in hardware */
    }
    if (ri->fieldoffset < 0) {
        lata_sysreg_write_hook(env, ri->name, value);
        return;
    }
    if (ri->fieldoffset > 0) {
        *(uint64_t *)((uint8_t *)env + ri->fieldoffset) = value;
        /* MMU configuration changed: the machine hook drops its SoftTLB. */
        lata_sysreg_write_hook(env, ri->name, value);
    }
}
