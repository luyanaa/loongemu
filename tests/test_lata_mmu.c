/*
 * LATA Stage-1 MMU through the machine (goal item 5).
 *
 * The scenario is the guest kernel's own early boot: it places page tables in
 * RAM, writes the MMU sysregs through the machine's sysreg API, and then
 * every access the guest mem-ops handle walks (or hits the SoftTLB). Pinned
 * here:
 *
 *   - MMU off: identity behaviour, byte-for-byte the default provider's;
 *   - a mapped page translates VA -> PA for load and store;
 *   - an unmapped VA is a translation fault, a RO page write a permission
 *     fault, and a guest-mapped-but-not-RAM PA reports unmapped;
 *   - a cross-page span needs every page mapped;
 *   - SCTLR_EL1.M gates the whole thing;
 *   - a TLBI makes a remap visible on the next access;
 *   - the fetch hook walks too: an unmapped PC reads as 0.
 */
#include <stdio.h>
#include <string.h>

#include "loongemu/lata-machine.h"
#include "loongemu/arm64_paging.h"
#include "cpregs.h"
#include "../target/arm/lata/include/lata-mem.h"

/* The cp-reg helpers (defined strongly in target/arm/lata/sysreg-lookup.c;
 * the declarations the emitted helper calls are compiled against are the
 * empty old-style ones in lata/compat/include/exec/helper-proto.h). */
const ARMCPRegInfo *helper_lookup_cp_reg(CPUARMState *env, uint32_t key);
uint64_t helper_get_cp_reg64(CPUARMState *env, const ARMCPRegInfo *ri);
void helper_set_cp_reg64(CPUARMState *env, const ARMCPRegInfo *ri,
                         uint64_t value);

/* Same XOR form as ENCODE_AA64_CP_REG (target/arm/tcg/translate.h). */
#define T_KEY(op0, op1, crn, crm, op2)                                    \
    ((int)(0) ^ ((crn) << 14) ^ ((crm) << 7) ^ ((op0) << 20) ^            \
     ((op1) << 11) ^ ((op2) << 17))

/* What the emitted helper calls do: lookup by key, then get/set. */
static const ARMCPRegInfo *mmu_lookup(uint32_t key)
{
    return helper_lookup_cp_reg(NULL, key);
}

static int checks;
static int failures;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("LATA-MMU: FAIL %s\n", msg);                              \
        }                                                                    \
    } while (0)

/* Page-table geometry (4 KiB granule, 48-bit VA, T0SZ=T1SZ=16, 4 levels).
 * T1SZ=0 is not a legal 48-bit configuration; the walker rejects it. */
#define T0SZ 16u
#define TCR_CONFIG (UINT64_C(16) | (UINT64_C(16) << 16) | \
                    (UINT64_C(2) << 30)) /* TG0=TG1=4K, T0SZ=T1SZ=16 */

/* Descriptor attribute bits (the walker's expectations, MAIR-normal). */
#define PTE_TYPE_PAGE UINT64_C(0x3)    /* valid + page (walker leaf form) */
#define PTE_VALID UINT64_C(0x1)
#define PTE_TABLE UINT64_C(0x2)
#define PTE_AF UINT64_C(0x400)         /* access flag */
#define PTE_SH_INNER UINT64_C(0x300) /* SH bits [9:8] = 0b11 */  /* SH = 0b11 */
#define PTE_AP_RW (UINT64_C(0) << 6)   /* EL1 rw, EL0 none */
#define PTE_AP_RO (UINT64_C(2) << 6)   /* EL1 ro */
#define PTE_AP_USER (UINT64_C(1) << 6) /* EL1 rw, EL0 rw (PAN's target) */
#define PTE_ATTR_NORM (UINT64_C(4) << 2)
/* This walker's leaf convention (pinned by test_arm64_paging): a 4 KiB page
 * at the last level carries desc&3 == 3. */

static uint64_t pa_of(LataMachine *m, uint64_t off)
{
    return LATA_MACHINE_RAM_BASE + off;
}

/* Build a one-page level-3 mapping: va -> pa. Intermediate tables come from
 * a bump allocator (one fresh page each), l0 is the level-0 root. */
static uint64_t pt_bump; /* RAM offset of the next free page-table page */

static void map_page(LataMachine *m, uint64_t l0, uint64_t va, uint64_t pa,
                     bool ro, bool user)
{
    uint8_t *ram = m->sys.mem.ram;
    uint64_t idx[4];
    uint64_t desc;
    uint64_t tables[4];
    int level;

    idx[0] = (va >> 39) & 0x1ffu;
    idx[1] = (va >> 30) & 0x1ffu;
    idx[2] = (va >> 21) & 0x1ffu;
    idx[3] = (va >> 12) & 0x1ffu;

    tables[0] = l0;
    for (level = 0; level < 3; level++) {
        uint64_t off = (tables[level] - LATA_MACHINE_RAM_BASE) +
                       8u * idx[level];
        uint64_t d;

        memcpy(&d, ram + off, 8);
        if ((d & PTE_VALID) == 0) {
            uint64_t next = LATA_MACHINE_RAM_BASE + pt_bump;

            pt_bump += 0x1000u;
            d = next | PTE_VALID | PTE_TABLE;
            memcpy(ram + off, &d, 8);
        }
        tables[level + 1] = d & UINT64_C(0x000ffffffffff000);
    }
    desc = pa | PTE_TYPE_PAGE | PTE_AF | PTE_SH_INNER | PTE_ATTR_NORM |
           (ro ? PTE_AP_RO : PTE_AP_RW);
    if (user) {
        desc = (desc & ~(UINT64_C(3) << 6)) | PTE_AP_USER;
    }
    {
        uint64_t off = (tables[3] - LATA_MACHINE_RAM_BASE) + 8u * idx[3];

        memcpy(ram + off, &desc, 8);
    }
}

/* Build a one-page 16 KiB-granule mapping: va -> pa. Three levels (L1..L3,
 * 11 index bits each); every table must be granule-aligned, so the bump
 * step is 0x4000 and table bases mask to 16 KiB. */
static void map_page_16k(LataMachine *m, uint64_t l1, uint64_t va, uint64_t pa,
                         bool ro, bool user)
{
    uint8_t *ram = m->sys.mem.ram;
    uint64_t idx[3];
    uint64_t desc;
    uint64_t tables[3];
    int level;

    idx[0] = (va >> 36) & 0x7ffu;
    idx[1] = (va >> 25) & 0x7ffu;
    idx[2] = (va >> 14) & 0x7ffu;

    tables[0] = l1;
    for (level = 0; level < 2; level++) {
        uint64_t off = (tables[level] - LATA_MACHINE_RAM_BASE) +
                       8u * idx[level];
        uint64_t d;

        memcpy(&d, ram + off, 8);
        if ((d & PTE_VALID) == 0) {
            uint64_t next = LATA_MACHINE_RAM_BASE + pt_bump;

            pt_bump += 0x4000u;
            d = next | PTE_VALID | PTE_TABLE;
            memcpy(ram + off, &d, 8);
        }
        tables[level + 1] = d & UINT64_C(0x000fffffffffc000);
    }
    desc = pa | PTE_TYPE_PAGE | PTE_AF | PTE_SH_INNER | PTE_ATTR_NORM |
           (ro ? PTE_AP_RO : PTE_AP_RW);
    if (user) {
        desc = (desc & ~(UINT64_C(3) << 6)) | PTE_AP_USER;
    }
    {
        uint64_t off = (tables[2] - LATA_MACHINE_RAM_BASE) + 8u * idx[2];

        memcpy(ram + off, &desc, 8);
    }
}

/* Build a 2 MiB block mapping at level 2: va -> pa (block descriptors are
 * how the kernel maps its image and the linear map during early boot). */
static int test_walker_read_u64(void *opaque, uint64_t pa, uint64_t *value)
{
    LataMachine *m = opaque;
    uint64_t off;

    if (m == NULL || m->sys.mem.ram == NULL || pa < LATA_MACHINE_RAM_BASE) {
        return -1;
    }
    off = pa - LATA_MACHINE_RAM_BASE;
    if (off + 8u > m->sys.mem.ram_size) {
        return -1;
    }
    memcpy(value, m->sys.mem.ram + off, 8);
    return 0;
}

static void map_block(LataMachine *m, uint64_t l0, uint64_t va, uint64_t pa,
                      uint32_t block_bits)
{
    uint8_t *ram = m->sys.mem.ram;
    uint64_t idx0 = (va >> 39) & 0x1ffu;
    uint64_t idx1 = (va >> 30) & 0x1ffu;
    uint64_t idx2 = (va >> 21) & 0x1ffu;
    uint64_t desc;
    uint64_t tables[3];
    int level;

    (void)block_bits; /* fixed at 2 MiB (level-2 block) for this test */
    tables[0] = l0;
    for (level = 0; level < 2; level++) {
        uint64_t off = (tables[level] - LATA_MACHINE_RAM_BASE) +
                       8u * (level == 0 ? idx0 : idx1);
        uint64_t d;

        memcpy(&d, ram + off, 8);
        if ((d & PTE_VALID) == 0) {
            uint64_t next = LATA_MACHINE_RAM_BASE + pt_bump;

            pt_bump += 0x1000u;
            d = next | PTE_VALID | PTE_TABLE;
            memcpy(ram + off, &d, 8);
        }
        tables[level + 1] = d & UINT64_C(0x000ffffffffff000);
    }
    desc = pa | PTE_VALID | PTE_AF | PTE_SH_INNER | PTE_ATTR_NORM | PTE_AP_RW;
    {
        uint64_t off = (tables[2] - LATA_MACHINE_RAM_BASE) + 8u * idx2;

        memcpy(ram + off, &desc, 8);
    }
}

int main(void)
{
    static uint8_t ram[4u << 20];
    setvbuf(stdout, NULL, _IONBF, 0); /* survive crashes in the middle */
    LataMachine machine;
    LataMachine *m = &machine;
    CPUARMState *env;
    const uint64_t l0 = pa_of(NULL, 0x100000); /* set after init */
    /* Low-half VAs (bit 55 clear -> TTBR0); the TTBR1 case is checked
     * separately at the end. */
    uint64_t code_va = UINT64_C(0x40010000);
    uint64_t data_va = UINT64_C(0x40020000);
    uint64_t ro_va = UINT64_C(0x40030000);
    uint64_t unmapped_va = UINT64_C(0x40040000);
    uint64_t val = 0;

    /* Machine init: 4 MiB RAM, one CPU. */
    CHECK(lata_machine_init(m, ram, sizeof(ram), 1, NULL, 0) == 1,
          "machine init");
    env = &m->cpu[0].env;
    lata_machine_mmu_ops_enable(m);

    /* Page tables: L0 root at RAM+0x100000, intermediates bump-allocated
     * from 0x101000 upward. */
    memset(ram, 0, sizeof(ram));
    pt_bump = 0x101000u;

    /* ---- MMU off: identity ------------------------------------------- */
    {
        uint64_t probe_va = LATA_MACHINE_RAM_BASE + 0x1234;

        ram[0x1234] = 0x5a;
        CHECK(lata_guest_mem_load(env, probe_va, 1, false, &val) ==
                  LATA_MEM_OK,
              "MMU off: identity load works");
        CHECK(val == 0x5a, "MMU off: identity load reads the byte");
        CHECK(lata_guest_mem_probe(env, UINT64_C(0x100000000), 1, false,
                                   false) == LATA_MEM_FAULT_UNMAPPED,
              "MMU off: the default address rules apply");
    }

    /* ---- Build tables, write sysregs, enable ------------------------- */
    map_page(m, l0, data_va, pa_of(m, 0x200000), false, false);
    map_page(m, l0, ro_va, pa_of(m, 0x210000), true, false);
    map_page(m, l0, code_va, pa_of(m, 0x220000), false, false);

    lata_machine_sysreg_write(m, 0, LATA_SYSREG_TTBR0_EL1, l0);
    lata_machine_sysreg_write(m, 0, LATA_SYSREG_TCR_EL1, TCR_CONFIG);
    lata_machine_sysreg_write(m, 0, LATA_SYSREG_MAIR_EL1, 0);
    CHECK(lata_machine_sysreg_read(m, 0, LATA_SYSREG_TTBR0_EL1) == l0,
          "TTBR0 round-trips");
    /* With SCTLR.M clear the identity model applies: data_va (0x40020000)
     * is below the RAM base, so it is not mapped at all. */
    CHECK(lata_guest_mem_load(env, data_va, 4, false, &val) ==
              LATA_MEM_FAULT_UNMAPPED,
          "MMU on but SCTLR.M clear: the identity rules apply");

    /* Identity rules still apply to the (unmapped) identity address. */
    CHECK(lata_guest_mem_probe(env, LATA_MACHINE_RAM_BASE + 0x1234, 1, false,
                               false) == LATA_MEM_OK,
          "SCTLR.M clear: the identity probe");

    lata_machine_sysreg_write(m, 0, LATA_SYSREG_SCTLR_EL1, 1u); /* M=1 */
    CHECK((lata_machine_sysreg_read(m, 0, LATA_SYSREG_SCTLR_EL1) & 1u) == 1u,
          "SCTLR round-trips");

    /* ---- Mapped page: VA -> PA for load and store -------------------- */
    CHECK(lata_guest_mem_probe(env, data_va, 4, false, false) == LATA_MEM_OK,
          "a mapped page probes OK");
    {
        uint8_t *pa_bytes = ram + 0x200000;

        pa_bytes[0] = 0x11;
        pa_bytes[1] = 0x22;
        pa_bytes[2] = 0x33;
        pa_bytes[3] = 0x44;
        CHECK(lata_guest_mem_load(env, data_va, 4, false, &val) ==
                  LATA_MEM_OK,
              "a mapped load walks");
        CHECK(val == 0x44332211, "the load reads the PA's bytes");

        CHECK(lata_guest_mem_store(env, data_va + 8, 8,
                                   UINT64_C(0x1122334455667788)) ==
                  LATA_MEM_OK,
              "a mapped store walks");
        uint64_t stored = 0;
        memcpy(&stored, ram + 0x200008, 8);
        CHECK(stored == UINT64_C(0x1122334455667788),
              "the store lands at the PA");
    }

    /* ---- Faults ------------------------------------------------------- */
    CHECK(lata_guest_mem_probe(env, unmapped_va, 4, false, false) ==
              LATA_MEM_FAULT_TRANSLATION,
          "an unmapped VA is a translation fault");
    CHECK(lata_guest_mem_probe(env, ro_va, 4, true, false) ==
              LATA_MEM_FAULT_PERMISSION,
          "a RO write is a permission fault");
    CHECK(lata_guest_mem_probe(env, ro_va, 4, false, false) == LATA_MEM_OK,
          "a RO read is fine");
    {
        /* A guest-mapped PA outside RAM: the walk succeeds, the access
         * cannot land. */
        map_page(m, l0, UINT64_C(0x40050000), UINT64_C(0x100000000), false, false);
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        CHECK(lata_guest_mem_probe(env, UINT64_C(0x40050000), 4,
                                   false, false) == LATA_MEM_FAULT_UNMAPPED,
              "a mapped-but-not-RAM PA reports unmapped");
    }

    /* ---- Device space: a mapped PA in the machine's MMIO window ---- */
    {
        /* Map a VA onto the UART's DR register: the checked path routes
         * the access to the machine's MMIO handler (the walk succeeds,
         * the PA lands outside RAM, the handler owns the effect). */
        uint64_t uart_va = UINT64_C(0x40060000);

        map_page(m, l0, uart_va, LATA_MACHINE_UART_BASE, false, false);
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        CHECK(lata_guest_mem_probe(env, uart_va, 4, false, false) ==
                  LATA_MEM_OK,
              "a device-window VA probes OK");
        CHECK(lata_guest_mem_probe(env, uart_va, 4, true, false) ==
                  LATA_MEM_OK,
              "a device-window store probe is fine too");
        CHECK(lata_guest_mem_load(env, uart_va, 4, false, &val) ==
                  LATA_MEM_OK,
              "a device load serves through the MMIO handler");
        CHECK(val == 0, "a DR load reads zero (no input)");
        CHECK(lata_guest_mem_store(env, uart_va, 4,
                                   UINT64_C(0x5a)) == LATA_MEM_OK,
              "a device store routes through the MMIO handler");
        CHECK(machine.uart_bytes == 1, "the UART saw exactly one byte");
        CHECK(lata_guest_mem_load(env, uart_va, 4, false, &val) ==
                  LATA_MEM_OK,
              "the DR load reads back zero (no input)");
        CHECK(machine.uart_bytes == 1,
              "the load did not disturb the UART");
    }

    /* ---- Cross-page span ---------------------------------------------- */
    {
        uint64_t edge = data_va + 0x0ffc; /* 8 bytes: 4 in this, 4 next page */

        /* The next page is unmapped: the whole span faults. */
        CHECK(lata_guest_mem_probe(env, edge, 8, false, false) ==
                  LATA_MEM_FAULT_TRANSLATION,
              "a cross-page span onto an unmapped page faults");
        map_page(m, l0, data_va + 0x1000, pa_of(m, 0x230000), false, false);
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        CHECK(lata_guest_mem_probe(env, edge, 8, false, false) == LATA_MEM_OK,
              "both pages mapped: the span probes OK");
    }

    /* ---- TLBI: a remap becomes visible -------------------------------- */
    {
        map_page(m, l0, data_va, pa_of(m, 0x240000), false, false); /* remap */
        lata_machine_tlbi(m, 0, LATA_TLBI_VAE1, data_va);
        ram[0x240000] = 0x99;
        CHECK(lata_guest_mem_load(env, data_va, 1, false, &val) ==
                  LATA_MEM_OK,
              "the remapped load walks");
        CHECK(val == 0x99, "after TLBI the new PA answers");
    }

    /* ---- Fetch walks too ---------------------------------------------- */
    {
        uint32_t insn = 0xd503201fu; /* nop */
        memcpy(ram + 0x220000, &insn, 4);
        CHECK(lata_guest_ldl(code_va) == insn,
              "the fetch hook translates (mapped PC)");
        CHECK(lata_guest_ldl(unmapped_va) == 0,
              "the fetch hook faults on an unmapped PC");
    }

    /* ---- TTBR1 split: a high VA (bit 55 set) walks TTBR1 -------------- */
    {
        /* 0xffffff8040000000 is a canonical TTBR1-half VA for a 48-bit VA
         * space. TTBR1 is still zero (empty tables): the walk must fault,
         * not fall through to TTBR0's mappings. */
        uint64_t high_va = UINT64_C(0xffffff8040000000);

        CHECK(lata_machine_sysreg_read(m, 0, LATA_SYSREG_TTBR1_EL1) == 0,
              "TTBR1 is unset so far");
        CHECK(lata_guest_mem_probe(env, high_va, 4, false, false) ==
                  LATA_MEM_FAULT_TRANSLATION,
              "a TTBR1 VA walks TTBR1's (empty) tables");
    }

    /* ---- MRS/MSR through the cp-reg helpers -------------------------- */
    /* Every access goes through helper_lookup_cp_reg first, exactly like
     * the emitted helper calls: key -> reginfo -> get/set. */
    {
        LataTimer *t = &m->cpu[0].timer;
        const ARMCPRegInfo *ri;

        /* SCTLR_EL1: the helper's field write lands in the env. */
        ri = mmu_lookup(T_KEY(3, 0, 1, 0, 0));
        CHECK(ri != NULL && strcmp(ri->name, "SCTLR_EL1") == 0,
              "lookup resolves SCTLR_EL1");
        helper_set_cp_reg64(env, ri, UINT64_C(0x1005));
        CHECK(env->sctlr_el1 == UINT64_C(0x1005),
              "helper MSR SCTLR_EL1 lands in the env");
        CHECK(helper_get_cp_reg64(env, ri) == UINT64_C(0x1005),
              "helper MRS SCTLR_EL1 reads it back");

        /* An unknown key resolves to NULL (fail closed, no garbage). */
        CHECK(mmu_lookup(T_KEY(3, 0, 15, 3, 7)) == NULL,
              "an unregistered key resolves to NULL");

        /* Timer: TVAL write -> CVAL = counter + (signed) TVAL; live
         * counter reads; CTL round-trip keeps ISTATUS read-only. */
        ri = mmu_lookup(T_KEY(3, 3, 14, 0, 0));
        CHECK(ri != NULL, "lookup resolves CNTFRQ_EL0");
        CHECK(helper_get_cp_reg64(env, ri) == lata_timer_read_cntfrq(t),
              "MRS CNTFRQ_EL0 comes from the timer");
        ri = mmu_lookup(T_KEY(3, 3, 14, 0, 1));
        {
            uint64_t before = helper_get_cp_reg64(env, ri);

            lata_timer_advance(t, 10);
            CHECK(helper_get_cp_reg64(env, ri) == before + 10,
                  "MRS CNTPCT_EL0 tracks the virtual counter");
        }
        ri = mmu_lookup(T_KEY(3, 3, 14, 2, 0));
        helper_set_cp_reg64(env, ri, 100);
        CHECK(lata_timer_read_tval(t) == 100,
              "MSR CNTP_TVAL_EL0 recomputes CVAL");
        ri = mmu_lookup(T_KEY(3, 3, 14, 2, 2));
        helper_set_cp_reg64(env, ri, UINT64_C(0x1234));
        CHECK(lata_timer_read_cval(t) == UINT64_C(0x1234),
              "MSR CNTP_CVAL_EL0 lands");
        ri = mmu_lookup(T_KEY(3, 3, 14, 2, 1));
        helper_set_cp_reg64(env, ri, LATA_TIMER_CTL_ENABLE);
        CHECK(lata_timer_read_ctl(t) == LATA_TIMER_CTL_ENABLE,
              "MSR CNTP_CTL_EL0 keeps ENABLE");
        /* TLBI encodings: resolved and routed (generation bump); a read
         * answers 0 and nothing crashes. */
        ri = mmu_lookup(T_KEY(1, 0, 8, 7, 0));
        CHECK(ri != NULL && strcmp(ri->name, "TLBI_VMALLE1") == 0,
              "lookup resolves TLBI_VMALLE1");
        helper_set_cp_reg64(env, ri, 0);
        CHECK(helper_get_cp_reg64(env, ri) == 0,
              "TLBI reads as zero and is routed");
    }

    /* ---- Cache maintenance through the hooks ------------------------- */
    {
        const ARMCPRegInfo *ri;
        uint8_t pat[64];
        uint64_t word = 0;

        /* DC ZVA: zero one 64-byte line through the guest MMU, leaving the
         * neighbours alone. data_va maps to RAM+0x200000; the line at
         * data_va+0x40 sits inside the mapped page (64-byte lines never
         * cross a 4 KiB boundary). */
        ri = mmu_lookup(T_KEY(1, 3, 7, 4, 1));
        CHECK(ri != NULL && strcmp(ri->name, "DC_ZVA") == 0,
              "lookup resolves DC_ZVA");
        memset(pat, 0xa5, sizeof(pat));
        CHECK(lata_guest_mem_store(env, data_va + 0x40, 64,
                                   0xa5a5a5a5a5a5a5a5ull) == LATA_MEM_OK,
              "the ZVA target line is written");
        CHECK(lata_guest_mem_load(env, data_va, 4, false, &word) ==
                  LATA_MEM_OK &&
              word != 0,
              "the neighbour line holds data");
        helper_set_cp_reg64(env, ri, data_va + 0x7f); /* misaligned */
        for (unsigned i = 0; i < 64; i += 8) {
            CHECK(lata_guest_mem_load(env, data_va + 0x40 + i, 8, false,
                                      &word) == LATA_MEM_OK &&
                      word == 0,
                  "DC ZVA zeroed the line");
        }
        CHECK(lata_guest_mem_load(env, data_va, 4, false, &word) ==
                  LATA_MEM_OK &&
              word != 0,
              "DC ZVA left the neighbour line alone");

        /* IC IVAU / IC IALLU: the SMC epoch moves; DC CIVAC does not. */
        ri = mmu_lookup(T_KEY(1, 3, 7, 5, 1));
        CHECK(ri != NULL && strcmp(ri->name, "IC_IVAU") == 0,
              "lookup resolves IC_IVAU");
        {
            uint64_t e0 = lata_machine_smc_epoch();

            helper_set_cp_reg64(env, ri, data_va);
            CHECK(lata_machine_smc_epoch() == e0 + 1,
                  "IC IVAU bumps the SMC epoch");
            ri = mmu_lookup(T_KEY(1, 0, 7, 5, 0));
            CHECK(ri != NULL && strcmp(ri->name, "IC_IALLU") == 0,
                  "lookup resolves IC_IALLU");
            helper_set_cp_reg64(env, ri, 0);
            CHECK(lata_machine_smc_epoch() == e0 + 2,
                  "IC IALLU bumps the SMC epoch");
            ri = mmu_lookup(T_KEY(1, 3, 7, 14, 1));
            CHECK(ri != NULL && strcmp(ri->name, "DC_CIVAC") == 0,
                  "lookup resolves DC_CIVAC");
            helper_set_cp_reg64(env, ri, data_va);
            CHECK(lata_machine_smc_epoch() == e0 + 2,
                  "DC CIVAC is a no-op on the coherent model");
            CHECK(helper_get_cp_reg64(env, ri) == 0,
                  "cache ops read as zero");
        }

        /* Cache geometry. */
        ri = mmu_lookup(T_KEY(3, 3, 0, 0, 1));
        CHECK(ri != NULL && helper_get_cp_reg64(env, ri) ==
                                UINT64_C(0x30040404),
              "MRS CTR_EL0 reports DIC|IDC and 64-byte lines");
        ri = mmu_lookup(T_KEY(3, 3, 0, 0, 7));
        CHECK(ri != NULL && helper_get_cp_reg64(env, ri) == 0x4u,
              "MRS DCZID_EL0 reports BS=64, not prohibited");
    }

    /* ---- PAN: EL1 loses data access to EL0-accessible mappings -------- */
    {
        uint64_t user_va = UINT64_C(0x40060000);

        map_page(m, l0, user_va, pa_of(m, 0x260000), false, true);
        CHECK(lata_guest_mem_probe(env, user_va, 4, false, false) ==
                  LATA_MEM_OK,
              "an EL0-accessible page is writable without PAN");

        env->pstate |= 1u << 23; /* PAN = 1 */
        CHECK(lata_guest_mem_probe(env, user_va, 4, false, false) ==
                  LATA_MEM_FAULT_PERMISSION,
              "PAN denies the EL0-accessible page");
        CHECK(lata_guest_mem_probe(env, data_va, 4, false, false) ==
                  LATA_MEM_OK,
              "PAN leaves plain EL1 mappings alone");
        CHECK(lata_guest_mem_probe(env, ro_va, 4, false, false) ==
                  LATA_MEM_OK,
              "PAN leaves EL1-only RO reads alone");

        env->pstate &= ~(1u << 23);
        CHECK(lata_guest_mem_probe(env, user_va, 4, false, false) ==
                  LATA_MEM_OK,
              "PAN clear restores the access");
    }

    /* ---- The direct-span fast path ------------------------------------- */
    {
        const uint64_t user_va = UINT64_C(0x40060000);
        const LataGuestMemOps *ops = lata_get_guest_mem_ops();
        const LataGuestMemDirectPolicy *policy;
        int64_t delta;
        uint64_t e0;

        CHECK(ops != NULL && ops->direct != NULL,
              "the machine publishes a direct policy");
        policy = ops->direct;
        CHECK(lata_guest_mem_direct_available(),
              "the direct path is available");

        /* Mapping changes move the epoch. */
        e0 = policy->epoch(env);
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        CHECK(policy->epoch(env) != e0, "a TLBI moves the direct epoch");

        /* MMU on, identity mapping, page warm in the SoftTLB: admitted with
         * the RAM delta; the native address lands in the ram array. */
        CHECK(lata_guest_mem_probe(env, data_va, 8, false, false) ==
                  LATA_MEM_OK,
              "the page is warm");
        e0 = policy->epoch(env);
        delta = lata_guest_mem_direct_admit_delta(env, data_va, 8, false, e0);
        CHECK(delta != LATA_DIRECT_SPAN_REJECTED_DELTA,
              "a warm identity span is admitted");
        {
            uint8_t *host = (uint8_t *)(uintptr_t)(data_va + (uint64_t)delta);

            *host = 0x77;
            CHECK(ram[0x240000] == 0x77,
                  "the direct host address lands in the ram array");
        }

        /* PAN vetoes the EL0-accessible page on the fast path: warm the
         * page first (with PAN clear the checked access works), then flip
         * PAN and watch admission reject it. */
        CHECK(lata_guest_mem_probe(env, user_va, 8, false, false) ==
                  LATA_MEM_OK,
              "the user page warms with PAN clear");
        env->pstate |= 1u << 23;
        e0 = policy->epoch(env);
        CHECK(lata_guest_mem_direct_admit_delta(env, user_va, 8, false, e0) ==
                  LATA_DIRECT_SPAN_REJECTED_DELTA,
              "PAN rejects the EL0-accessible span");
        env->pstate &= ~(1u << 23);
        e0 = policy->epoch(env);
        CHECK(lata_guest_mem_direct_admit_delta(env, user_va, 8, false, e0) !=
                  LATA_DIRECT_SPAN_REJECTED_DELTA,
              "PAN clear re-admits the span");

        /* A KASLR-shaped span: a 2 MiB block mapping whose PA sits 2 MiB
         * BELOW the VA's block base (the kernel image mapped at a shifted
         * VA). The delta must be the signed offset, and the native host
         * address must land on the PA - the linux boot died on exactly
         * this shape when the applied delta had the wrong sign. */
        {
            const uint64_t blk_va = UINT64_C(0xffff800081600000);
            /* va - 0x1400000: a 2 MiB-aligned PA inside the 4 MiB ram, at a
             * negative VA->PA offset (the KASLR shape). */
            const uint64_t blk_pa = UINT64_C(0x80200000);
            const uint64_t l0_hi = pa_of(m, 0x350000); /* TTBR1 root */

            map_block(m, l0_hi, blk_va, blk_pa, 21);
            lata_machine_sysreg_write(m, 0, LATA_SYSREG_TTBR1_EL1, l0_hi);
            lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
            {
                Arm64WalkResult wr;
                Arm64Translation trw;
                Arm64PagingMemory wm;

                wm.opaque = m;
                wm.read_u64 = test_walker_read_u64;
                wr = arm64_walk_ex(&wm, env->ttbr0_el1, env->ttbr1_el1,
                                   env->tcr_el1, env->sctlr_el1,
                                   blk_va + 0x123000, ARM64_ACCESS_READ,
                                   &trw);
                printf("LATA-MMU: debug walk r=%d pa=%#lx level=%u "
                       "bits=%u ttbr1=%#lx tcr=%#lx\n",
                       (int)wr, (unsigned long)trw.pa, trw.level,
                       trw.page_bits, (unsigned long)env->ttbr1_el1,
                       (unsigned long)env->tcr_el1);
            }
            CHECK(lata_guest_mem_probe(env, blk_va + 0x123000, 8, false,
                                       false) == LATA_MEM_OK,
                  "the 2 MiB block page warms");
            e0 = policy->epoch(env);
            delta = lata_guest_mem_direct_admit_delta(env, blk_va + 0x123000,
                                                      8, false, e0);
            CHECK(delta != LATA_DIRECT_SPAN_REJECTED_DELTA,
                  "a shifted 2 MiB block span is admitted");
            {
                uint64_t host =
                    (blk_va + 0x123000) + (uint64_t)delta;
                uint8_t *hp = (uint8_t *)(uintptr_t)host;

                /* The native address is a HOST pointer into the ram
                 * array, not the guest PA: it must land at the block's
                 * offset. */
                CHECK(host - (uintptr_t)ram ==
                          (blk_pa - LATA_MACHINE_RAM_BASE) + 0x123000,
                      "the shifted block delta maps onto the true PA");
                hp[0] = 0x5c;
                hp[1] = 0x5d;
                CHECK(ram[0x200000 + 0x123000] == 0x5c &&
                          ram[0x200000 + 0x123001] == 0x5d,
                      "the direct write lands at the true PA");
            }
        }

        /* A cold page (TLBI, no refill): rejected, not guessed. */
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        e0 = policy->epoch(env);
        CHECK(lata_guest_mem_direct_admit_delta(env, data_va, 8, false, e0) ==
                  LATA_DIRECT_SPAN_REJECTED_DELTA,
              "a cold span is rejected");

        /* Stale proof: the embedded epoch must match. */
        CHECK(lata_guest_mem_probe(env, data_va, 8, false, false) ==
                  LATA_MEM_OK,
              "the page warms again");
        e0 = policy->epoch(env);
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        CHECK(lata_guest_mem_probe(env, data_va, 8, false, false) ==
                  LATA_MEM_OK,
              "warm again under the new epoch");
        CHECK(lata_guest_mem_direct_admit_delta(env, data_va, 8, false, e0) ==
                  LATA_DIRECT_SPAN_REJECTED_DELTA,
              "a stale epoch is rejected");

        /* MMU off: RAM admitted, outside RAM rejected. */
        lata_machine_sysreg_write(m, 0, LATA_SYSREG_SCTLR_EL1, 0);
        e0 = policy->epoch(env);
        delta = lata_guest_mem_direct_admit_delta(
            env, LATA_MACHINE_RAM_BASE + 0x3000, 8, true, e0);
        CHECK(delta != LATA_DIRECT_SPAN_REJECTED_DELTA,
              "MMU off: a RAM span is admitted");
        {
            uint8_t *host =
                (uint8_t *)(uintptr_t)(LATA_MACHINE_RAM_BASE + 0x3000 +
                                       (uint64_t)delta);

            *host = 0x5e;
            CHECK(ram[0x3000] == 0x5e,
                  "MMU off: the direct store lands in the ram array");
        }
        CHECK(lata_guest_mem_direct_admit_delta(
                  env, UINT64_C(0x100000000), 8, false, e0) ==
                  LATA_DIRECT_SPAN_REJECTED_DELTA,
              "MMU off: an out-of-RAM span is rejected");
    }

    /* ---- The 16 KiB granule (the Apple guest case) -------------------- */
    {
        const uint64_t va = UINT64_C(0x40060000);   /* 16 KiB aligned */
        const uint64_t pa = pa_of(m, 0x300000);     /* 16 KiB aligned */
        const uint64_t ro_va = UINT64_C(0x40070000);
        const uint64_t l1 = pa_of(m, 0x310000);
        uint64_t val16 = 0;

        /* T0SZ = 17 -> 47-bit VA; TG0 = 0b10 -> 16 KiB: three levels, 11
         * index bits each, granule-aligned tables (bump step 0x4000). */
        pt_bump = 0x320000u;
        map_page_16k(m, l1, va, pa, false, false);
        map_page_16k(m, l1, ro_va, pa_of(m, 0x314000), true, false);

        lata_machine_sysreg_write(m, 0, LATA_SYSREG_TTBR0_EL1, l1);
        lata_machine_sysreg_write(m, 0, LATA_SYSREG_TCR_EL1,
                                  17u | (UINT64_C(2) << 14));
        lata_machine_sysreg_write(m, 0, LATA_SYSREG_SCTLR_EL1, 1u);

        CHECK(lata_guest_mem_load(env, va, 8, false, &val16) == LATA_MEM_OK,
              "a 16 KiB-mapped page loads");
        CHECK(lata_guest_mem_load(env, va + 0x3000, 8, false, &val16) ==
                  LATA_MEM_OK,
              "a non-start sub-page of the same 16 KiB page loads");
        CHECK(lata_guest_mem_load(env, va + 0x3ff8, 8, false, &val16) ==
                  LATA_MEM_OK,
              "the last 8 bytes of the 16 KiB page load");
        CHECK(lata_guest_mem_load(env, va + 0x4000, 8, false, &val16) ==
                  LATA_MEM_FAULT_TRANSLATION,
              "the next 16 KiB page is not mapped");

        CHECK(lata_guest_mem_store(env, va + 0x2008, 8,
                                   UINT64_C(0xa1b2c3d4e5f60718)) ==
                  LATA_MEM_OK,
              "a store into a middle sub-page walks");
        CHECK(ram[0x300000 + 0x2008] == 0x18 && ram[0x30000f + 0x2000] == 0xa1,
              "the store landed at the 16 KiB leaf's PA");
        CHECK(lata_guest_mem_load(env, va + 0x2008, 8, false, &val16) ==
                  LATA_MEM_OK && val16 == UINT64_C(0xa1b2c3d4e5f60718),
              "the store reads back through the SoftTLB");

        CHECK(lata_guest_mem_store(env, ro_va + 0x2000, 4, 0) ==
                  LATA_MEM_FAULT_PERMISSION,
              "a RO 16 KiB page denies writes in every sub-page");
        CHECK(lata_guest_mem_load(env, ro_va + 0x2000, 4, false, &val16) ==
                  LATA_MEM_OK,
              "a RO 16 KiB page still reads");

        /* A TLBI drops the granule entries wholesale; the next access
         * re-walks and still resolves. */
        lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
        CHECK(lata_guest_mem_load(env, va + 0x3000, 8, false, &val16) ==
                  LATA_MEM_OK,
              "after a TLBI the 16 KiB page re-walks");

        /* ---- The coarse probe and the RAM guard ---------------------- */
        {
            const LataGuestMemOps *ops2 = lata_get_guest_mem_ops();
            const LataGuestMemDirectPolicy *policy2 = ops2->direct;
            uint64_t e1;

            lata_machine_tlbi(m, 0, LATA_TLBI_VMALLE1, 0);
            CHECK(lata_guest_mem_probe(env, va, 4, false, false) ==
                      LATA_MEM_OK,
                  "one sub-page warms the 16 KiB leaf");
            e1 = policy2->epoch(env);
            /* The 4 KiB bucket of sub-page 2 is cold, so an admission there
             * can only come from the coarse entry: this is one walk per
             * leaf, not one per sub-page. */
            CHECK(lata_guest_mem_direct_admit_delta(env, va + 0x2008, 8,
                                                    false,
                                                    e1) !=
                      LATA_DIRECT_SPAN_REJECTED_DELTA,
                  "the coarse entry admits an untouched sub-page");
            {
                int64_t d = lata_guest_mem_direct_admit_delta(
                    env, va + 0x2008, 8, false, e1);
                uint8_t *host = (uint8_t *)(uintptr_t)(va + 0x2008 +
                                                       (uint64_t)d);

                *host = 0x3c;
                CHECK(ram[0x300000 + 0x2008] == 0x3c,
                      "the coarse delta lands at the leaf's PA");
            }
            /* A span reaching into a second, unwarmed leaf is rejected. */
            CHECK(lata_guest_mem_direct_admit_delta(env, va + 0x3000, 0x2000,
                                                    false, e1) ==
                      LATA_DIRECT_SPAN_REJECTED_DELTA,
                  "an unwarmed second leaf rejects the cross-leaf span");
            map_page_16k(m, l1, va + 0x4000, pa + 0x4000, false, false);
            CHECK(lata_guest_mem_probe(env, va + 0x4000, 4, false, false) ==
                      LATA_MEM_OK,
                  "the second leaf warms");
            e1 = policy2->epoch(env);
            CHECK(lata_guest_mem_direct_admit_delta(env, va + 0x3000, 0x2000,
                                                    false, e1) !=
                      LATA_DIRECT_SPAN_REJECTED_DELTA,
                  "two warm contiguous leaves admit the cross-leaf span");

            /* A leaf mapped off the RAM array is not a RAM window: the
             * checked path reports unmapped and the fast path must not turn
             * the mapping into a host address. */
            map_page_16k(m, l1, va + 0x8000, UINT64_C(0x04000000), false,
                         false);
            CHECK(lata_guest_mem_probe(env, va + 0x8000, 4, false, false) ==
                      LATA_MEM_FAULT_UNMAPPED,
                  "a leaf mapped off the RAM array reports unmapped");
            e1 = policy2->epoch(env);
            CHECK(lata_guest_mem_direct_admit_delta(env, va + 0x8000, 8,
                                                    false, e1) ==
                      LATA_DIRECT_SPAN_REJECTED_DELTA,
                  "a mapped-but-not-RAM leaf is never admitted");
        }

        /* Restore the 4 KiB configuration for the direct-span checks that
         * follow (they probe TCR-configured geometry). */
        lata_machine_sysreg_write(m, 0, LATA_SYSREG_TTBR0_EL1, l0);
        lata_machine_sysreg_write(m, 0, LATA_SYSREG_TCR_EL1, TCR_CONFIG);
        lata_machine_sysreg_write(m, 0, LATA_SYSREG_SCTLR_EL1, 0);
    }

    printf("checks %d failures %d\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
