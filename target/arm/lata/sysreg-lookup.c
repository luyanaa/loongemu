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
#include "lata-cpu-profile.h"

#define LATA_WEAK __attribute__((weak))

/* Defined weak in lata/runtime.c; lata_cpu_profile_apply() sets it from the
 * profile and the ISA test toggles it per feature group. */
extern bool lata_isa_optional_features;

typedef struct LataSysRegEntry {
    int key;
    const char *name;
    int fieldoffset; /* < 0: a side-effect register, no field of its own */
} LataSysRegEntry;

/* ---- ID space: the armv8-base profile -----------------------------------
 *
 * Read-only, no side effects, no env field: served from the profile in
 * lata-cpu-profile.h. Registers absent from this list read as zero when a
 * guest MRS decodes them (RES0 for the profile), which is exactly what the
 * not-implemented fields claim. */
typedef struct LataIdRegEntry {
    int key;
    const char *name;
    uint64_t value;
} LataIdRegEntry;

static const LataIdRegEntry g_id_reg_table[] = {
    { LATA_SYS_KEY(3, 0, 0, 0, 0), "MIDR_EL1", LATA_PROFILE_MIDR_EL1 },
    /* MPIDR is per-vCPU (Aff0 = hart id); the value here is unused, the
     * reader special-cases the name. */
    { LATA_SYS_KEY(3, 0, 0, 0, 5), "MPIDR_EL1", 0 },
    { LATA_SYS_KEY(3, 0, 0, 0, 6), "REVIDR_EL1", 0 },
    { LATA_SYS_KEY(3, 0, 0, 1, 0), "ID_PFR0_EL1", 0 },   /* no AArch32 */
    { LATA_SYS_KEY(3, 0, 0, 1, 1), "ID_PFR1_EL1", 0 },
    { LATA_SYS_KEY(3, 0, 0, 1, 2), "ID_DFR0_EL1", 0 },
    { LATA_SYS_KEY(3, 0, 0, 4, 0), "ID_AA64PFR0_EL1",
      LATA_PROFILE_ID_AA64PFR0_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 4, 1), "ID_AA64PFR1_EL1",
      LATA_PROFILE_ID_AA64PFR1_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 4, 4), "ID_AA64ZFR0_EL1",
      LATA_PROFILE_ID_AA64ZFR0_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 5, 0), "ID_AA64DFR0_EL1",
      LATA_PROFILE_ID_AA64DFR0_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 5, 1), "ID_AA64DFR1_EL1",
      LATA_PROFILE_ID_AA64DFR1_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 6, 0), "ID_AA64ISAR0_EL1",
      LATA_PROFILE_ID_AA64ISAR0_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 6, 1), "ID_AA64ISAR1_EL1",
      LATA_PROFILE_ID_AA64ISAR1_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 6, 2), "ID_AA64ISAR2_EL1",
      LATA_PROFILE_ID_AA64ISAR2_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 7, 0), "ID_AA64MMFR0_EL1",
      LATA_PROFILE_ID_AA64MMFR0_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 7, 1), "ID_AA64MMFR1_EL1",
      LATA_PROFILE_ID_AA64MMFR1_EL1 },
    { LATA_SYS_KEY(3, 0, 0, 7, 2), "ID_AA64MMFR2_EL1",
      LATA_PROFILE_ID_AA64MMFR2_EL1 },
    /* Cache geometry now lives here too, next to the ID registers it is
     * probed with (was duplicated in the machine read hook). */
    { LATA_SYS_KEY(3, 3, 0, 0, 1), "CTR_EL0", LATA_PROFILE_CTR_EL0 },
    { LATA_SYS_KEY(3, 3, 0, 0, 7), "DCZID_EL0", LATA_PROFILE_DCZID_EL0 },
    /* Current exception level: EL1 only in this machine (the value is
     * fixed; head.S's boot-mode check spins forever on an EL0 answer). */
    { LATA_SYS_KEY(3, 0, 4, 2, 2), "CurrentEL", LATA_PROFILE_CURRENTEL },
    /* DAIF reads the live PSTATE mask bits (the reader special-cases the
     * name; the value here is unused). */
    { LATA_SYS_KEY(3, 3, 4, 2, 1), "DAIF", 0 },
};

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
    /* SP_EL0: the AArch64 kernel keeps `current` here at EL1; the scheduler
     * reads it constantly (mrs sp_el0 / msr sp_el0 in entry.S and context
     * switch). Unmodeled, every `current` dereference faults. */
    { LATA_SYS_KEY(3, 0, 4, 1, 0), "SP_EL0",
      (int)offsetof(CPUARMState, sp_el0) },
    /* TPIDR_EL1: the per-CPU offset (0 for CPU 0 in this machine). */
    { LATA_SYS_KEY(3, 0, 13, 0, 4), "TPIDR_EL1",
      (int)offsetof(CPUARMState, tpidr_el1) },
    /* FAR_EL1: the faulting VA of the last data/instruction abort, which
     * the machine records in sve_ctrl.last_fault_va before delivery. */
    { LATA_SYS_KEY(3, 0, 6, 0, 0), "FAR_EL1",
      (int)offsetof(CPUARMState, sve_ctrl.last_fault_va) },
    /* FAR_EL1: the faulting VA of the last data/instruction abort, which
     * the machine records in sve_ctrl.last_fault_va before delivery. */
    { LATA_SYS_KEY(3, 0, 6, 0, 0), "FAR_EL1",
      (int)offsetof(CPUARMState, sve_ctrl.last_fault_va) },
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
    { LATA_SYS_KEY(3, 3, 14, 3, 0), "CNTV_TVAL_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 3, 1), "CNTV_CTL_EL0", -1 },
    { LATA_SYS_KEY(3, 3, 14, 3, 2), "CNTV_CVAL_EL0", -1 },
    /* Cache maintenance (op0=1 class; Rt carries the VA, IALLU ignores it). */
    { LATA_SYS_KEY(1, 3, 7, 4, 1), "DC_ZVA", -1 },
    { LATA_SYS_KEY(1, 3, 7, 5, 1), "IC_IVAU", -1 },
    { LATA_SYS_KEY(1, 0, 7, 5, 0), "IC_IALLU", -1 },
    { LATA_SYS_KEY(1, 3, 7, 10, 1), "DC_CVAC", -1 },
    { LATA_SYS_KEY(1, 3, 7, 10, 2), "DC_CVAP", -1 },
    { LATA_SYS_KEY(1, 3, 7, 11, 1), "DC_CVAU", -1 },
    { LATA_SYS_KEY(1, 3, 7, 14, 1), "DC_CIVAC", -1 },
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

/* ---- the armv8-base profile ------------------------------------------- */

uint64_t lata_cpu_profile_read_id(void *envp, const char *name)
{
    CPUARMState *env = envp;
    size_t i;

    /* MPIDR is per-vCPU: Aff0 carries the hart id, MP bit set. */
    if (name != NULL && strcmp(name, "MPIDR_EL1") == 0) {
        uint64_t hartid = env != NULL ? (uint64_t)env->hartid : 0;

        return LATA_PROFILE_MPIDR_BASE | (hartid & UINT64_C(0xff));
    }
    /* DAIF reads the live PSTATE mask bits. */
    if (name != NULL && strcmp(name, "DAIF") == 0 && env != NULL) {
        return (((uint64_t)env->pstate) >> 6) & 0xfu;
    }
    /* DAIF reads the live PSTATE mask bits. */
    if (name != NULL && strcmp(name, "DAIF") == 0) {
        uint32_t pstate = env != NULL ? (uint32_t)env->pstate : 0;

        return (pstate >> 6) & 0xfu;
    }
    for (i = 0; i < sizeof(g_id_reg_table) / sizeof(g_id_reg_table[0]); i++) {
        if (strcmp(g_id_reg_table[i].name, name) == 0) {
            return g_id_reg_table[i].value;
        }
    }
    return 0; /* not advertised: RES0 for the profile */
}

void lata_cpu_profile_apply(void)
{
    /* The profile claims CRC32, RDM, DotProd and SB; the encoder gates
     * (dc_isar_feature) must accept those encodings for the claim to hold. */
    lata_isa_optional_features = true;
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
    for (i = 0; i < sizeof(g_id_reg_table) / sizeof(g_id_reg_table[0]); i++) {
        if (g_id_reg_table[i].key == (int)key) {
            resolved.name = g_id_reg_table[i].name;
            resolved.type = 0;
            resolved.fieldoffset = LATA_SYSREG_FIELD_ID;
            resolved.resetvalue = g_id_reg_table[i].value;
            resolved.accessfn = NULL;
            resolved.fgt = false;
            resolved.readfn = NULL;
            resolved.writefn = NULL;
            return &resolved;
        }
    }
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
    if (ri->fieldoffset == LATA_SYSREG_FIELD_ID) {
        /* ID space: read-only, from the profile; MPIDR reads per-hart. */
        return lata_cpu_profile_read_id(env, ri->name);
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
    if (ri->fieldoffset == LATA_SYSREG_FIELD_ID) {
        return; /* ID space: RES0, writes ignored at this privilege */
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
