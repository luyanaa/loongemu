/*
 * LATA guest CPU profile: "armv8-base".
 *
 * Single source of truth for what the LATA CPU advertises to a guest.
 * The constraint this file encodes is the one the review demanded: the ID
 * space must describe only what actually executes. Everything here is
 * checked against the implemented translations (translate-a64.c) and the
 * machine-layer features (GICv2, generic timer, Stage-1 MMU); a feature is
 * either implemented AND advertised, or NI (0 / 0b1111) in both places.
 *
 * Baseline: ARMv8.5-A as a *ceiling*, per the user's constraint. The
 * advertised set is the v8.0 architecture plus the v8.1..v8.5 extensions
 * LATA implements end to end:
 *
 *   Advertised (implemented, see the per-register notes below):
 *     AArch64 EL0/EL1 only        PFR0.EL0=EL1=1, EL2=EL3=0
 *     FP + AdvSIMD                PFR0.FP=AdvSIMD=0 (IMP)
 *     GICv2 CPU interface         PFR0.GIC=1
 *     FEAT_LSE                    ISAR0.ATOMIC=2
 *     FEAT_CRC32                  ISAR0.CRC32=1
 *     FEAT_RDM                    ISAR0.RDM=1
 *     FEAT_DotProd                ISAR0.DP=1
 *     FEAT_SB                     ISAR1.SB=1
 *     FEAT_LRCPC (LDAPR)          ISAR1.LRCPC=1
 *     FEAT_DPB (DC CVAP)          ISAR1.DPB=1
 *     FEAT_PAN                    MMFR1.PAN=1
 *     FEAT_UAO                    MMFR2.UAO=1
 *     4 KiB granule, 48-bit PA    MMFR0.TGRAN4=IMP, PARANGE=0b0101
 *     v8 debug architecture       DFR0.DebugVer=6 (read-only regs RAZ/WI)
 *
 *   Deliberately NOT advertised (decoders reject or trap, so claiming them
 *   would lie to the kernel's feature detection):
 *     SVE/SME/SVE2, MTE, BTI/PAC, FLAGM, crypto (AES/SHA/SM3/SM4), RNDR,
 *     AArch32 (PFR0/1 = 0), EL2/EL3, 16K/64K granules, ECV/FGT, HW AF/DBM.
 *
 * The kernel trusts these registers: Alpine's 6.6 virt kernel compiles
 * LSE/PAN/UAO/UAO in but probes them through the ID space at boot, so an
 * honest table is what makes the feature gating consistent.
 */
#ifndef LATA_CPU_PROFILE_H
#define LATA_CPU_PROFILE_H

#include <stdint.h>

/*
 * Sysreg encoding key, same XOR form as ENCODE_AA64_CP_REG in the LATA
 * compat translate.h (op0:op1:CRn:CRm:op2 packed into one int).
 */
#define LATA_SYS_KEY(op0, op1, crn, crm, op2)                            \
    ((int)(0) ^ ((crn) << 14) ^ ((crm) << 7) ^ ((op0) << 20) ^          \
     ((op1) << 11) ^ ((op2) << 17))

/*
 * fieldoffset sentinel in the sysreg table: an ID-space register, read-only,
 * served by lata_cpu_profile_read_id() rather than an env field or the
 * machine-side side-effect hooks. (fieldoffset < 0 keeps the existing
 * "not a plain field" contract; -2 is distinct from the -1 hook registers.)
 */
#define LATA_SYSREG_FIELD_ID (-2)

/*
 * Profile constants. Exported so the host tests can assert the table
 * against the same values the guest sees; the sysreg table below is the
 * only consumer in production code.
 */

/* Cortex-A53 r0p4, the same identification QEMU virt exposes. */
#define LATA_PROFILE_MIDR_EL1     UINT64_C(0x410fd034)
/* MP bit set, Aff0 = hart id; U=0 (multiprocessor). */
#define LATA_PROFILE_MPIDR_BASE   UINT64_C(0x80000000)

/* EL0=EL1=AArch64, FP=AdvSIMD=IMP, GIC=1 (GICv2 CPU interface). */
#define LATA_PROFILE_ID_AA64PFR0_EL1                                    \
    (UINT64_C(1) | (UINT64_C(1) << 4) | (UINT64_C(1) << 24))
/* BTI/SSBS/MTE/SME all NI. */
#define LATA_PROFILE_ID_AA64PFR1_EL1      UINT64_C(0)
#define LATA_PROFILE_ID_AA64ZFR0_EL1      UINT64_C(0)   /* SVE not advertised */
/* DebugVer=6 (v8 debug; debug regs RAZ/WI here), PMUver=0. */
#define LATA_PROFILE_ID_AA64DFR0_EL1      (UINT64_C(6) << 0)
#define LATA_PROFILE_ID_AA64DFR1_EL1      UINT64_C(0)

/* CRC32 | ATOMIC=LSE(2) | RDM | DP(DotProd). */
#define LATA_PROFILE_ID_AA64ISAR0_EL1                                   \
    ((UINT64_C(1) << 16) | (UINT64_C(2) << 20) | (UINT64_C(1) << 28) |  \
     (UINT64_C(1) << 44))
/* DPB | LRCPC | SB. */
#define LATA_PROFILE_ID_AA64ISAR1_EL1                                   \
    ((UINT64_C(1) << 0) | (UINT64_C(1) << 20) | (UINT64_C(1) << 36))
/* v8.5 has MOPS/CLRBHB/WFxT; none implemented, all NI. */
#define LATA_PROFILE_ID_AA64ISAR2_EL1     UINT64_C(0)

/* TGRAN16=NI | TGRAN64=NI | PARANGE=48-bit. TGRAN4=IMP (4 KiB). */
#define LATA_PROFILE_ID_AA64MMFR0_EL1                                   \
    ((UINT64_C(0xF) << 20) | (UINT64_C(0xF) << 24) | UINT64_C(5))
/* PAN=IMP, everything else NI (no HAFDBS, no VH, no HPDS hardware update). */
#define LATA_PROFILE_ID_AA64MMFR1_EL1     (UINT64_C(1) << 20)
/* UAO=IMP, no CnP/LSM/IESB/EVT/E0PD, 48-bit VA (VARange=0). */
#define LATA_PROFILE_ID_AA64MMFR2_EL1     (UINT64_C(1) << 4)

/* Cache geometry (DIC|IDC set, 64-byte lines in both dimensions).
 * DminLine lives at bits[19:16] as log2(words): the old value left that
 * nibble at 0, which the kernel's `4 << DminLine` line-size computation
 * turned into 4-byte clean loops - 16x the DC-maintenance work on every
 * cacheable byte the boot touches. */
#define LATA_PROFILE_CTR_EL0              UINT64_C(0x30040404)
/* BS=64 bytes (0b0100), DC ZVA permitted. */
#define LATA_PROFILE_DCZID_EL0            UINT64_C(0x4)
/* The machine runs EL1 only: CurrentEL reads 0b0100 (EL1). head.S's boot
 * mode check spins forever on an EL0 answer - a RAZ here is not a laziness
 * excuse, it is a wrong answer. */
#define LATA_PROFILE_CURRENTEL            UINT64_C(0x4)

/*
 * Read an ID-space register through the profile. `env` is the CPUARMState
 * of the reading vCPU (only MPIDR needs it, for the hart id); a NULL env
 * still yields the static registers. Unknown names read as zero - the ID
 * space is RES0 for this profile.
 */
uint64_t lata_cpu_profile_read_id(void *env, const char *name);

/*
 * Bring the translator's feature gates in line with the profile: FEAT_RDM,
 * DotProd, CRC32 and SB are all claimed by the table above, so the encoders
 * must accept them. Call once at machine init; the bare ISA test toggles
 * the same switch per group and must not be overridden.
 */
void lata_cpu_profile_apply(void);

#endif /* LATA_CPU_PROFILE_H */
