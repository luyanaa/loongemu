/*
 * LATA Stage-1 MMU wiring: guest sysregs -> SoftTLB -> arm64 walker -> RAM.
 *
 * The walker (loongemu/arm64_paging.h) turns a guest VA into a guest PA and
 * reports the fault the hardware would raise; this file connects it to the
 * machine's RAM and publishes the translating LataGuestMemOps the translator's
 * memory helpers call. Until SCTLR_EL1.M is set the ops behave exactly like
 * the default identity provider, so a bare-metal guest is unaffected.
 *
 * First version = checked slow path only: every access walks or hits the
 * SoftTLB, and the direct-span policy stays NULL. The fetch hook
 * (lata_guest_ldl) walks as well, so instruction fetch honours the guest MMU.
 *
 * One machine per process is assumed (the bare harness runs one); the module
 * keeps the machine pointer the ops and the fetch hook resolve state through.
 */
#include <string.h>

#include "loongemu/lata-machine.h"
#include "loongemu/arm64_paging.h"
#include "loongemu/lata_gic.h"

#include "cpregs.h"
/* The bound translate context (fetch-side cpu_state) and the guest-mem
 * status/ops vocabulary; explicit path so -I dirs cannot shadow them. */
#include "../target/arm/lata/include/lata.h"
#include "../target/arm/lata/include/lata-mem.h"

#define LATA_MMU_MIN(a, b) (((a) < (b)) ? (a) : (b))

/* ---- Module state ------------------------------------------------------ */

static LataMachine *g_mmu_machine;

/* Direct-mapped SoftTLB: one entry per hash bucket, tagged with the
 * generation so a TLBI invalidates wholesale without touching the array.
 *
 * The entry carries the granule the walk reported (page_bits): masks key
 * off the entry's own leaf size, so a 16 KiB macOS mapping covers its
 * whole page in one entry and the 4 KiB SBSA path is byte-identical to
 * before. Buckets still hash the 4 KiB page, so the sub-pages of one
 * 16 KiB leaf hash apart and each fills its own copy -- correct for any
 * granule, at four walks per 16 KiB page. A granule-keyed probe (one
 * walk per leaf, and a direct-span fast path that composes with coarse
 * leaves) is the follow-up; until then direct_span_admissible() below
 * honestly declines 16 KiB spans because their per-4K deltas differ. */
#define LATA_SOFTTLB_BUCKETS 256
typedef struct LataSoftTlbEntry {
    uint64_t va_page;
    uint64_t pa_page;
    uint32_t perm;     /* effective R/W/X at fill time */
    uint32_t el0_perm; /* R/W the mapping grants EL0 (PAN's input) */
    uint32_t gen_lo;   /* low 32 bits of the generation at fill time */
    uint32_t page_bits; /* the leaf granule: 12, 14, 16, or a block size */
} LataSoftTlbEntry;

static LataSoftTlbEntry g_softtlb[LATA_MACHINE_MAX_CPU][LATA_SOFTTLB_BUCKETS];
/*
 * The coarse-leaf probe: entries whose leaf is larger than 4 KiB (the 16 KiB
 * macOS granule, 64 KiB, or a block) cannot be reached from a 4 KiB-hashed
 * bucket when the access lands in a later sub-page, so they also live here,
 * hashed by the 16 KiB page.  Without it a 16 KiB leaf costs one walk per
 * 4 KiB sub-page.
 */
#define LATA_GRANULETLB_BUCKETS 64
static LataSoftTlbEntry
    g_granuletlb[LATA_MACHINE_MAX_CPU][LATA_GRANULETLB_BUCKETS];
static uint64_t g_softtlb_generation[LATA_MACHINE_MAX_CPU];

static uint32_t softtlb_gen(uint32_t cpu)
{
    return (uint32_t)g_softtlb_generation[cpu];
}

static uint32_t softtlb_bucket(uint64_t va)
{
    return (uint32_t)((va >> 12) % LATA_SOFTTLB_BUCKETS);
}

static uint32_t granuletlb_bucket(uint64_t va)
{
    return (uint32_t)((va >> 14) % LATA_GRANULETLB_BUCKETS);
}

/* The entry that covers `va`, from the 4 KiB array first and the coarse
 * array second; NULL when neither holds a live covering entry.  The entry's
 * own page_bits decides the coverage, so a 16 KiB entry answers for every
 * one of its sub-pages. */
static const LataSoftTlbEntry *softtlb_entry(uint32_t cpu, uint64_t va)
{
    const uint32_t gen = softtlb_gen(cpu);
    const LataSoftTlbEntry *e = &g_softtlb[cpu][softtlb_bucket(va)];

    /* perm != 0 is the "filled" mark: a never-written entry has gen 0, and
     * generation 0 matches a fresh CPU. */
    if (e->gen_lo == gen && e->perm != 0u &&
        e->va_page == (va & ~((UINT64_C(1) << e->page_bits) - 1u))) {
        return e;
    }
    e = &g_granuletlb[cpu][granuletlb_bucket(va)];
    if (e->gen_lo == gen && e->perm != 0u &&
        e->va_page == (va & ~((UINT64_C(1) << e->page_bits) - 1u))) {
        return e;
    }
    return NULL;
}

static void softtlb_store(LataSoftTlbEntry *e, uint64_t va,
                          const Arm64Translation *tr, uint32_t gen)
{
    uint64_t page_mask = (UINT64_C(1) << tr->page_bits) - 1u;

    e->va_page = va & ~page_mask;
    e->pa_page = tr->pa & ~page_mask;
    e->perm = tr->perm;
    e->el0_perm = tr->el0_perm;
    e->gen_lo = gen;
    e->page_bits = tr->page_bits;
}

static void softtlb_fill(uint32_t cpu, uint64_t va, const Arm64Translation *tr)
{
    const uint32_t gen = softtlb_gen(cpu);

    /* The 4 KiB bucket serves the sub-page that took the walk. */
    softtlb_store(&g_softtlb[cpu][softtlb_bucket(va)], va, tr, gen);
    if (tr->page_bits > 12u) {
        /* The coarse bucket serves every sub-page of the same leaf. */
        softtlb_store(&g_granuletlb[cpu][granuletlb_bucket(va)], va, tr, gen);
    }
}

/* ---- The walker's memory callback: guest RAM through the board --------- */

static int walker_read_u64(void *opaque, uint64_t pa, uint64_t *value)
{
    LataMachine *m = (LataMachine *)opaque;
    uint64_t off;

    /* The walker's convention: 0 on success, non-zero on failure. */
    if (m == NULL || m->sys.mem.ram == NULL || value == NULL) {
        return -1;
    }
    if (pa < LATA_MACHINE_RAM_BASE) {
        return -1;
    }
    off = pa - LATA_MACHINE_RAM_BASE;
    if (off + 8u > m->sys.mem.ram_size) {
        return -1;
    }
    memcpy(value, m->sys.mem.ram + off, 8); /* guest RAM is little-endian */
    return 0;
}

static const Arm64PagingMemory g_walker_mem = {
    .opaque = NULL, /* set to the machine at enable time */
    .read_u64 = walker_read_u64,
};

/* ---- Translation: VA -> PA with the SoftTLB in front ------------------- */

/* Maps a walk outcome onto the checked mem-ops status vocabulary. */
static LataGuestMemStatus walk_status(Arm64WalkResult r)
{
    switch (r) {
    case ARM64_WALK_OK:
        return LATA_MEM_OK;
    case ARM64_WALK_NOT_PRESENT:
    case ARM64_WALK_ADDRESS_SIZE:
    case ARM64_WALK_RESERVED:
    case ARM64_WALK_UNSUPPORTED:
        return LATA_MEM_FAULT_TRANSLATION;
    case ARM64_WALK_PROTECTION:
        return LATA_MEM_FAULT_PERMISSION;
    default:
        return LATA_MEM_FAULT_TRANSLATION;
    }
}

/* PSTATE.PAN (bit 23): when set at EL1, privileged data accesses to pages
 * the mapping grants EL0 are permission faults, whatever the EL1 rights say.
 * PSTATE.UAO (bit 25): unprivileged LDTR/STTR accesses use the EL1 view. */
#define LATA_PSTATE_PAN (UINT32_C(1) << 23)
#define LATA_PSTATE_UAO (UINT32_C(1) << 25)

static uint32_t access_bits(size_t size, bool is_write, uint64_t vaddr)
{
    uint32_t a = is_write ? ARM64_ACCESS_WRITE : ARM64_ACCESS_READ;

    (void)size;
    (void)vaddr;
    return a;
}

/*
 * Translate one page of `vaddr` (the 4 KiB page it starts in must cover the
 * whole [vaddr, vaddr+size) span; the caller splits cross-page accesses).
 * Fills the SoftTLB on a miss. `pa_page_base` returns the PA of vaddr.
 */
static LataGuestMemStatus translate_one(LataMachine *m, CPUARMState *env,
                                        uint32_t cpu, uint64_t vaddr,
                                        size_t size, bool is_write,
                                        bool is_unpriv, uint64_t *pa)
{
    uint32_t need = is_write ? (ARM64_ACCESS_WRITE | ARM64_ACCESS_READ)
                             : ARM64_ACCESS_READ;
    uint64_t page_end = (vaddr & ~UINT64_C(0xfff)) + 0x1000u;
    /* The permission view follows the whole access context, not just the
     * unpriv flag: an EL0 execution (pstate EL = 0) applies the EL0 rights
     * to every plain access; LDTR/STTR at EL1+ request the EL0 view unless
     * UAO restores the privileged one. */
    uint32_t current_el = (env->pstate >> 2) & 3u;
    bool user_view = (current_el == 0) ||
                     (is_unpriv && (env->pstate & LATA_PSTATE_UAO) == 0);
    /* PAN gates privileged data accesses only (EL1+, plain forms). */
    bool priv_data = (current_el != 0) && !is_unpriv;

    if (vaddr + size > page_end) {
        return LATA_MEM_FAULT_ALIGNMENT; /* caller splits cross-page spans */
    }
    {
        /* One probe covers both the PAN gate and the hit: the entry that
         * answers for this address, whatever its leaf granule. */
        const LataSoftTlbEntry *e = softtlb_entry(cpu, vaddr);
        const uint32_t rw = ARM64_ACCESS_READ | ARM64_ACCESS_WRITE;

        if (e != NULL) {
            /* PAN: a privileged data access to a mapping that grants EL0 the
             * right is a permission fault, whatever the EL1 rights say. It
             * can flip mid-TB, so it is never folded into the cached word. */
            if (priv_data && (env->pstate & LATA_PSTATE_PAN) != 0 &&
                (e->el0_perm & need & rw) != 0) {
                return LATA_MEM_FAULT_PERMISSION;
            }
            if ((e->perm & need) == need &&
                (!user_view || (e->el0_perm & need & rw) == (need & rw))) {
                *pa = e->pa_page + (vaddr &
                                    ((UINT64_C(1) << e->page_bits) - 1u));
                return LATA_MEM_OK;
            }
        }
    }
    {
        Arm64WalkResult r;
        Arm64Translation tr;
        Arm64PagingMemory mem = g_walker_mem;

        mem.opaque = m;
        r = arm64_walk_ex(&mem, env->ttbr0_el1, env->ttbr1_el1, env->tcr_el1,
                          env->sctlr_el1, vaddr, access_bits(size, is_write,
                                                             vaddr),
                          &tr);
        if (r != ARM64_WALK_OK) {
            return walk_status(r);
        }
        if (priv_data && (env->pstate & LATA_PSTATE_PAN) != 0 &&
            (tr.el0_perm & need &
             (ARM64_ACCESS_READ | ARM64_ACCESS_WRITE)) != 0) {
            return LATA_MEM_FAULT_PERMISSION; /* PAN: do not fill the TLB */
        }
        if (user_view &&
            (tr.el0_perm & need &
             (ARM64_ACCESS_READ | ARM64_ACCESS_WRITE)) !=
                (need & (ARM64_ACCESS_READ | ARM64_ACCESS_WRITE))) {
            return LATA_MEM_FAULT_PERMISSION; /* unpriv, denied at EL0 */
        }
        softtlb_fill(cpu, vaddr, &tr);
        *pa = tr.pa;   /* the walk already resolved this address */
        return LATA_MEM_OK;
    }
}

/* PA -> host pointer into the machine's RAM, or NULL when outside. */
static uint8_t *ram_ptr(LataMachine *m, uint64_t pa, size_t size)
{
    uint64_t off;

    if (m->sys.mem.ram == NULL || pa < LATA_MACHINE_RAM_BASE) {
        return NULL;
    }
    off = pa - LATA_MACHINE_RAM_BASE;
    if (off + size > m->sys.mem.ram_size) {
        return NULL;
    }
    return m->sys.mem.ram + off;
}

/*
 * One access, MMU on. Walks every page the span touches (a cross-page span
 * needs all of its pages mapped with the access permission).
 */
static LataGuestMemStatus mmu_access(LataMachine *m, CPUARMState *env,
                                     uint32_t cpu, uint64_t vaddr, size_t size,
                                     bool is_write, bool is_exec,
                                     bool is_unpriv, uint64_t *host_p)
{
    LataGuestMemStatus st;
    uint64_t pa = 0;
    uint64_t first_page = vaddr & ~UINT64_C(0xfff);
    uint64_t last_byte = vaddr + (size == 0 ? 0 : size - 1);
    uint64_t last_page = last_byte & ~UINT64_C(0xfff);
    uint64_t page;

    if (size == 0) {
        return LATA_MEM_OK;
    }
    (void)is_exec;
    for (page = first_page; page <= last_page; page += 0x1000u) {
        /* Walk the page this chunk starts in; translate_one requires the
         * chunk to stay inside it. */
        uint64_t lo = vaddr < page ? page : vaddr;
        uint64_t hi = (vaddr + size <= page + 0x1000u)
                          ? vaddr + size
                          : page + 0x1000u;

        st = translate_one(m, env, cpu, lo, (size_t)(hi - lo), is_write,
                           is_unpriv, &pa);
        if (st != LATA_MEM_OK) {
            return st;
        }
    }
    /* The access starts in `first_page`, which the loop mapped: its PA. */
    st = translate_one(m, env, cpu, vaddr,
                       (size_t)(LATA_MMU_MIN(vaddr + size,
                                             first_page + 0x1000u) - vaddr),
                       is_write, is_unpriv, &pa);
    if (st != LATA_MEM_OK) {
        return st;
    }
    *host_p = (uint64_t)(uintptr_t)ram_ptr(m, pa, size);
    if (*host_p == 0) {
        return LATA_MEM_FAULT_UNMAPPED; /* mapped in the guest, not in RAM */
    }
    return LATA_MEM_OK;
}

/* ---- Device space: the machine's MMIO handlers ------------------------- */

/* The guest-physical window the machine routes to its devices: GICD/GICC,
 * the PL011 UART, the exit device and the banked timer window. Everything
 * below RAM_BASE or inside RAM is memory; outside RAM but inside this window
 * the walk's PA is served by the handlers, not faulted. */
#define LATA_MMIO_WINDOW_BASE UINT64_C(0x1c000000)
#define LATA_MMIO_WINDOW_END  UINT64_C(0x1c100000)

static bool pa_in_device_window(uint64_t pa, size_t size)
{
    return size > 0u && size <= 8u &&
           pa >= LATA_MMIO_WINDOW_BASE && pa + size <= LATA_MMIO_WINDOW_END;
}

/*
 * One device access: walk the guest page, then serve the PA through the
 * machine's MMIO handlers. Device spans never cross pages (device registers
 * are page-contained), so one walk covers the access. The value channel
 * carries the store datum or the load result; NULL value means a probe,
 * which only proves the mapping and performs no side effect.
 */
static LataGuestMemStatus mmu_access_dev(LataMachine *m, CPUARMState *env,
                                         uint32_t cpu, uint64_t vaddr,
                                         size_t size, bool is_write,
                                         bool is_unpriv, uint64_t *value)
{
    LataGuestMemStatus st;
    uint64_t pa = 0;

    if (value == NULL) {
        return LATA_MEM_FAULT_TRANSLATION;
    }
    st = translate_one(m, env, cpu, vaddr, size, is_write, is_unpriv, &pa);
    if (st != LATA_MEM_OK) {
        return st;
    }
    if (!pa_in_device_window(pa, size)) {
        return LATA_MEM_FAULT_UNMAPPED;
    }
    if (is_write) {
        lata_machine_mmio_write(m, cpu, pa, (unsigned)size, *value);
    } else {
        *value = lata_machine_mmio_read(m, cpu, pa, (unsigned)size);
    }
    return LATA_MEM_OK;
}

/* The UNMAPPED fallback shared by the checked wrappers: walk-OK but outside
 * RAM. Device space goes through the machine's MMIO handlers; anything else
 * stays unmapped. `value` is the store datum or the load result; NULL means
 * a probe, which only proves the mapping and performs no side effect. */
static LataGuestMemStatus mmu_access_dev_fallback(LataMachine *m,
                                                  CPUARMState *env,
                                                  uint32_t cpu, uint64_t vaddr,
                                                  size_t size, bool is_write,
                                                  bool is_unpriv,
                                                  uint64_t *value)
{
    if (value == NULL) {
        /* A probe: prove the mapping, perform no side effect. */
        uint64_t pa = 0;
        LataGuestMemStatus st;

        st = translate_one(m, env, cpu, vaddr, size, is_write, is_unpriv,
                           &pa);
        if (st != LATA_MEM_OK) {
            return st;
        }
        return pa_in_device_window(pa, size) ? LATA_MEM_OK
                                             : LATA_MEM_FAULT_UNMAPPED;
    }
    return mmu_access_dev(m, env, cpu, vaddr, size, is_write, is_unpriv,
                          value);
}

/* Sign-extend a loaded value of `size` bytes (shared by the RAM and the
 * device load paths). */
static uint64_t load_sign_extend(uint64_t val, size_t size, bool is_signed)
{
    if (!is_signed) {
        return val;
    }
    switch (size) {
    case 1: return (uint64_t)(int64_t)(int8_t)val;
    case 2: return (uint64_t)(int64_t)(int16_t)val;
    case 4: return (uint64_t)(int64_t)(int32_t)val;
    default: return val;
    }
}

/* ---- The LataGuestMemOps surface --------------------------------------- */

/* MMU off: the machine's identity model — guest VA == guest PA, and the PA
 * lands in the board's RAM array. (The DEFAULT ops' identity is the bare
 * harness's VA==host-VA mapping, which does not hold in a hosted test.) */
static uint8_t *identity_ptr(LataMachine *m, uint64_t va, size_t size)
{
    if (va < LATA_MACHINE_RAM_BASE) {
        return NULL; /* null page and below: never mapped */
    }
    return ram_ptr(m, va, size);
}

static LataGuestMemStatus identity_probe(LataMachine *m, uint64_t vaddr,
                                         size_t size, bool is_write)
{
    if (vaddr < UINT64_C(0x1000) || vaddr > UINT64_MAX - size) {
        return LATA_MEM_FAULT_TRANSLATION;
    }
    if (identity_ptr(m, vaddr, size) == NULL) {
        return LATA_MEM_FAULT_UNMAPPED;
    }
    (void)is_write;
    return LATA_MEM_OK;
}

/* MMU on: SCTLR_EL1.M set. */
static int mmu_on(const CPUARMState *env)
{
    return env != NULL && (env->sctlr_el1 & 1u) != 0;
}

static LataGuestMemStatus mmu_probe(CPUARMState *env, uint64_t vaddr,
                                    size_t size, bool is_write, bool clean_tbi)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host;
    LataGuestMemStatus st;

    if (m == NULL || !mmu_on(env)) {
        (void)clean_tbi;
        return identity_probe(m, vaddr, size, is_write);
    }
    /* clean_tBI: the checked path takes the address as-is; TBI is an
     * instruction-bit detail the lowering applies before calling. */
    (void)clean_tbi;
    st = mmu_access(m, env, env->hartid, vaddr, size, is_write, false,
                    false, &host);
    if (st == LATA_MEM_FAULT_UNMAPPED) {
        /* walk-OK but not RAM: device space. A probe only proves the
         * mapping; it performs no side effect. */
        st = mmu_access_dev_fallback(m, env, env->hartid, vaddr, size,
                                     is_write, false, NULL);
    }
    return st;
}

static LataGuestMemStatus mmu_load(CPUARMState *env, uint64_t vaddr,
                                   size_t size, bool is_signed,
                                   uint64_t *out_value)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host = 0;
    LataGuestMemStatus st;
    uint64_t val = 0;
    const volatile uint8_t *p;

    if (m == NULL || !mmu_on(env)) {
        const volatile uint8_t *ip;

        st = identity_probe(m, vaddr, size, false);
        if (st != LATA_MEM_OK) {
            return st;
        }
        if (out_value == NULL) {
            return LATA_MEM_FAULT_TRANSLATION;
        }
        ip = (const volatile uint8_t *)(uintptr_t)identity_ptr(m, vaddr, size);
        val = 0;
        for (size_t i = 0; i < size && i < 8; ++i) {
            val |= (uint64_t)ip[i] << (i * 8u);
        }
        if (is_signed) {
            switch (size) {
            case 1: val = (uint64_t)(int64_t)(int8_t)val; break;
            case 2: val = (uint64_t)(int64_t)(int16_t)val; break;
            case 4: val = (uint64_t)(int64_t)(int32_t)val; break;
            default: break;
            }
        }
        *out_value = val;
        return LATA_MEM_OK;
    }
    st = mmu_access(m, env, env->hartid, vaddr, size, false, false, false,
                        &host);
    if (st == LATA_MEM_FAULT_UNMAPPED && out_value != NULL) {
        /* walk-OK but not RAM: device space. */
        uint64_t devval = 0;

        st = mmu_access_dev_fallback(m, env, env->hartid, vaddr, size, false,
                                     false, &devval);
        if (st != LATA_MEM_OK) {
            return st;
        }
        *out_value = load_sign_extend(devval, size, is_signed);
        return LATA_MEM_OK;
    }
    if (st != LATA_MEM_OK) {
        return st;
    }
    p = (const volatile uint8_t *)(uintptr_t)host;
    for (size_t i = 0; i < size && i < 8; ++i) {
        val |= (uint64_t)p[i] << (i * 8u);
    }
    val = load_sign_extend(val, size, is_signed);
    if (out_value != NULL) {
        *out_value = val;
    }
    return LATA_MEM_OK;
}

static LataGuestMemStatus mmu_store(CPUARMState *env, uint64_t vaddr,
                                    size_t size, uint64_t value)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host = 0;
    LataGuestMemStatus st;
    volatile uint8_t *p;

    if (m == NULL || !mmu_on(env)) {
        volatile uint8_t *ip;

        st = identity_probe(m, vaddr, size, true);
        if (st != LATA_MEM_OK) {
            return st;
        }
        ip = (volatile uint8_t *)(uintptr_t)identity_ptr(m, vaddr, size);
        for (size_t i = 0; i < size && i < 8; ++i) {
            ip[i] = (uint8_t)(value >> (i * 8u));
        }
        return LATA_MEM_OK;
    }
    st = mmu_access(m, env, env->hartid, vaddr, size, true, false, false,
                        &host);
    if (st == LATA_MEM_FAULT_UNMAPPED) {
        /* walk-OK but not RAM: device space; the handler owns the effect. */
        uint64_t devval = value;

        st = mmu_access_dev_fallback(m, env, env->hartid, vaddr, size, true,
                                     false, &devval);
        if (st != LATA_MEM_OK) {
            return st;
        }
        return LATA_MEM_OK;
    }
    if (st != LATA_MEM_OK) {
        return st;
    }
    p = (volatile uint8_t *)(uintptr_t)host;
    for (size_t i = 0; i < size && i < 8; ++i) {
        p[i] = (uint8_t)(value >> (i * 8u));
    }
    return LATA_MEM_OK;
}

static LataGuestMemStatus mmu_load_bytes(CPUARMState *env, uint64_t vaddr,
                                         void *dst, size_t size)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host = 0;
    LataGuestMemStatus st;

    if (m == NULL || !mmu_on(env)) {
        const uint8_t *ip;

        st = identity_probe(m, vaddr, size, false);
        if (st != LATA_MEM_OK) {
            return st;
        }
        if (dst == NULL) {
            return LATA_MEM_FAULT_TRANSLATION;
        }
        ip = identity_ptr(m, vaddr, size);
        memcpy(dst, ip, size);
        return LATA_MEM_OK;
    }
    /* Walk the whole span, then copy. A device span wider than 8 bytes is
     * not served by the value-channel handlers: fault it (device bulk reads
     * are not a thing this machine models). */
    st = mmu_access(m, env, env->hartid, vaddr, size, false, false, false,
                        &host);
    if (st == LATA_MEM_FAULT_UNMAPPED) {
        return mmu_access_dev_fallback(m, env, env->hartid, vaddr, size,
                                       false, false, NULL);
    }
    if (st != LATA_MEM_OK) {
        return st;
    }
    if (dst == NULL) {
        return LATA_MEM_FAULT_TRANSLATION;
    }
    memcpy(dst, (const void *)(uintptr_t)host, size);
    return LATA_MEM_OK;
}

static LataGuestMemStatus mmu_store_bytes(CPUARMState *env, uint64_t vaddr,
                                          const void *src, size_t size)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host = 0;
    LataGuestMemStatus st;

    if (m == NULL || !mmu_on(env)) {
        uint8_t *ip;

        st = identity_probe(m, vaddr, size, true);
        if (st != LATA_MEM_OK) {
            return st;
        }
        if (src == NULL) {
            return LATA_MEM_FAULT_TRANSLATION;
        }
        ip = identity_ptr(m, vaddr, size);
        memcpy(ip, src, size);
        return LATA_MEM_OK;
    }
    st = mmu_access(m, env, env->hartid, vaddr, size, true, false, false,
                        &host);
    if (st == LATA_MEM_FAULT_UNMAPPED) {
        return mmu_access_dev_fallback(m, env, env->hartid, vaddr, size,
                                       true, false, NULL);
    }
    if (st != LATA_MEM_OK) {
        return st;
    }
    if (src == NULL) {
        return LATA_MEM_FAULT_TRANSLATION;
    }
    memcpy((void *)(uintptr_t)host, src, size);
    return LATA_MEM_OK;
}

/* ---- LDTR/STTR: the unprivileged access forms ---------------------------
 *
 * Same walk, EL0 view: the permission decision reads the mapping's
 * el0_perm (unless UAO restores the privileged view); PAN does not apply.
 * The SoftTLB entry keeps the privileged perm word - the unpriv decision
 * is made against the el0_perm carried alongside it.
 */
static LataGuestMemStatus mmu_load_unpriv(CPUARMState *env, uint64_t vaddr,
                                          size_t size, bool is_signed,
                                          uint64_t *out_value)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host = 0;
    LataGuestMemStatus st;
    uint64_t val = 0;
    const volatile uint8_t *p;

    if (m == NULL || !mmu_on(env)) {
        /* Identity model: the default access form (no permission model). */
        return mmu_load(env, vaddr, size, is_signed, out_value);
    }
    st = mmu_access(m, env, env->hartid, vaddr, size, false, false, true,
                    &host);
    if (st == LATA_MEM_FAULT_UNMAPPED && out_value != NULL) {
        /* walk-OK but not RAM: device space (the EL0 view of a device). */
        uint64_t devval = 0;

        st = mmu_access_dev_fallback(m, env, env->hartid, vaddr, size, false,
                                     true, &devval);
        if (st != LATA_MEM_OK) {
            return st;
        }
        *out_value = load_sign_extend(devval, size, is_signed);
        return LATA_MEM_OK;
    }
    if (st != LATA_MEM_OK) {
        return st;
    }
    p = (const volatile uint8_t *)(uintptr_t)host;
    switch (size) {
    case 1:
        val = p[0];
        if (is_signed) {
            val = (uint64_t)(int64_t)(int8_t)val;
        }
        break;
    case 2:
        val = (uint64_t)p[0] | ((uint64_t)p[1] << 8);
        if (is_signed) {
            val = (uint64_t)(int64_t)(int16_t)val;
        }
        break;
    case 4:
        val = (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
              ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24);
        if (is_signed) {
            val = (uint64_t)(int64_t)(int32_t)val;
        }
        break;
    default:
        for (unsigned i = 0; i < 8; ++i) {
            val |= (uint64_t)p[i] << (8u * i);
        }
        break;
    }
    *out_value = val;
    return LATA_MEM_OK;
}

static LataGuestMemStatus mmu_store_unpriv(CPUARMState *env, uint64_t vaddr,
                                           size_t size, uint64_t value)
{
    LataMachine *m = g_mmu_machine;
    uint64_t host = 0;
    LataGuestMemStatus st;
    volatile uint8_t *p;

    if (m == NULL || !mmu_on(env)) {
        return mmu_store(env, vaddr, size, value);
    }
    st = mmu_access(m, env, env->hartid, vaddr, size, true, false, true,
                    &host);
    if (st == LATA_MEM_FAULT_UNMAPPED) {
        /* walk-OK but not RAM: device space (the EL0 view of a device). */
        uint64_t devval = value;

        st = mmu_access_dev_fallback(m, env, env->hartid, vaddr, size, true,
                                     true, &devval);
        if (st != LATA_MEM_OK) {
            return st;
        }
        return LATA_MEM_OK;
    }
    if (st != LATA_MEM_OK) {
        return st;
    }
    p = (volatile uint8_t *)(uintptr_t)host;
    switch (size) {
    case 1:
        p[0] = (uint8_t)value;
        break;
    case 2:
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8);
        break;
    case 4:
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8);
        p[2] = (uint8_t)(value >> 16);
        p[3] = (uint8_t)(value >> 24);
        break;
    default:
        for (unsigned i = 0; i < 8; ++i) {
            p[i] = (uint8_t)(value >> (8u * i));
        }
        break;
    }
    return LATA_MEM_OK;
}

/* ---- The direct-span policy: RAM windows ---------------------------------
 *
 * The fast path the lowering emits: one runtime admission call, then raw
 * host loads/stores at `vaddr + delta`. Admissible spans:
 *
 *   - MMU off: any span fully inside the machine's RAM (identity);
 *   - MMU on: every page of the span must sit in this CPU's SoftTLB with
 *     the requested permission, the PAs must be contiguous, and PAN must
 *     not deny the access (a PAN-denied span is rejected so the checked
 *     path raises the precise permission fault).
 *
 * The epoch folds the SoftTLB generation with PAN/UAO, so any mapping or
 * permission change invalidates proofs embedded in already-generated code.
 */
static int64_t g_direct_delta[LATA_MACHINE_MAX_CPU];

/* Isolation switch for the direct-span fast path (see the note inside
 * direct_span_admissible). Exposed for the linux bring-up harness. */
int g_direct_disabled;
void lata_mmu_direct_disable(void) { g_direct_disabled = 1; }

static uint64_t direct_epoch(CPUARMState *env)
{
    uint64_t gen = 0;
    uint32_t ps = 0;

    if (env != NULL) {
        if (env->hartid < LATA_MACHINE_MAX_CPU) {
            gen = g_softtlb_generation[env->hartid];
        }
        ps = env->pstate;
    }
    return (gen << 2) | ((ps >> 23) & 1u) | (((ps >> 25) & 1u) << 1);
}

static bool span_in_ram(LataMachine *m, uint64_t vaddr, uint64_t size)
{
    return vaddr >= LATA_MACHINE_RAM_BASE &&
           size <= m->sys.mem.ram_size &&
           vaddr - LATA_MACHINE_RAM_BASE <= m->sys.mem.ram_size - size;
}

static bool direct_span_admissible(CPUARMState *env, uint64_t vaddr,
                                   uint64_t size, bool is_write)
{
    LataMachine *m = g_mmu_machine;

    /* TEMPORARY isolation switch: the linux boot hit a host fault with a
     * direct-span delta applied to the wrong site (the KASLR-shifted image
     * mapping). Force the checked path until that is root-caused. */
    if (g_direct_disabled) {
        (void)env; (void)vaddr; (void)size; (void)is_write;
        return false;
    }
    uint32_t cpu;
    uint32_t need;
    bool pan;
    uint64_t page;
    uint64_t last_page;
    int64_t delta0 = -1;

    if (m == NULL || env == NULL || env->hartid >= m->ncpu || size == 0) {
        return false;
    }
    cpu = env->hartid;
    if ((env->sctlr_el1 & 1u) == 0) {
        /* MMU off: identity into the RAM array; everything else is
         * device/MMIO territory and stays on the checked path. */
        if (!span_in_ram(m, vaddr, size)) {
            return false;
        }
        g_direct_delta[cpu] = (int64_t)((uintptr_t)m->sys.mem.ram -
                                        LATA_MACHINE_RAM_BASE);
        return true;
    }
    need = is_write ? (ARM64_ACCESS_WRITE | ARM64_ACCESS_READ)
                    : ARM64_ACCESS_READ;
    pan = (env->pstate & LATA_PSTATE_PAN) != 0;
    page = vaddr & ~UINT64_C(0xfff);
    last_page = (vaddr + size - 1) & ~UINT64_C(0xfff);
    delta0 = -1;
    for (;;) {
        /* The entry that covers this chunk, whatever its leaf granule. */
        const LataSoftTlbEntry *e = softtlb_entry(cpu, page);
        uint64_t leaf_size;
        uint64_t leaf_base;
        int64_t delta;

        if (e == NULL) {
            return false; /* cold chunk: the checked path fills the TLB */
        }
        if ((e->perm & need) != need) {
            return false;
        }
        if (pan && (e->el0_perm & need &
                    (ARM64_ACCESS_READ | ARM64_ACCESS_WRITE)) != 0) {
            return false; /* the checked path raises the precise fault */
        }
        if (e->pa_page < LATA_MACHINE_RAM_BASE ||
            e->pa_page - LATA_MACHINE_RAM_BASE >
                m->sys.mem.ram_size -
                    ((UINT64_C(1) << e->page_bits) - 1u)) {
            /* Mapped, but not onto the RAM array (device space): the fast
             * path must not turn that into a host address. */
            return false;
        }
        /* The leaf's own base decides the chunk delta, so all four 4 KiB
         * chunks of one 16 KiB leaf report the same delta. */
        leaf_size = UINT64_C(1) << e->page_bits;
        leaf_base = page & ~(leaf_size - 1u);
        delta = (int64_t)(e->pa_page - leaf_base) +
                (int64_t)((uintptr_t)m->sys.mem.ram -
                          LATA_MACHINE_RAM_BASE);
        if (delta0 == -1) {
            delta0 = delta;
        } else if (delta != delta0) {
            return false; /* PA mapping not contiguous across the span */
        }
        if (page >= last_page) {
            break;
        }
        /* Skip the rest of this leaf: the entry already answered for it. */
        page = leaf_base + leaf_size;
    }
    g_direct_delta[cpu] = delta0;
    return true;
}

static uint64_t direct_host_offset(CPUARMState *env, uint64_t vaddr)
{
    (void)vaddr;

    return (env != NULL && env->hartid < LATA_MACHINE_MAX_CPU)
               ? (uint64_t)g_direct_delta[env->hartid]
               : 0;
}

static const LataGuestMemDirectPolicy g_machine_direct_policy = {
    .name = "lata-machine-ram",
    .epoch = direct_epoch,
    .span_admissible = direct_span_admissible,
    .host_offset = direct_host_offset,
};

const LataGuestMemOps lata_machine_guest_mem_ops = {
    .probe = mmu_probe,
    .load = mmu_load,
    .store = mmu_store,
    .direct = &g_machine_direct_policy,
    .load_unpriv = mmu_load_unpriv,
    .store_unpriv = mmu_store_unpriv,
    .load_bytes = mmu_load_bytes,
    .store_bytes = mmu_store_bytes,
    .va_is_hpa_identity = false,
};

/* ---- Fetch: the strong guest-fetch hook walks too ---------------------- */

/* Not in the bare image: the bare-metal tests own the fetch hook (identity
 * mapping, no machine RAM model to walk through). */
#ifndef LATA_MACHINE_NO_FETCH_HOOK
uint32_t lata_guest_ldl(uint64_t addr)
{
    LataMachine *m = g_mmu_machine;
    CPUARMState *env;
    uint64_t host = 0;

    if (m == NULL) {
        return 0;
    }
    /* The translating hart is whoever the dispatcher bound last: the shared
     * translate context's cpu_state. Fall back to the boot CPU outside a
     * dispatch (e.g. the very first fetch). */
    {
        LataContext *ctx = lata_context_current();

        env = (ctx != NULL && ctx->cpu_state != NULL)
                  ? (CPUARMState *)(void *)ctx->cpu_state
                  : &m->cpu[m->boot_cpu].env;
    }
    if (!mmu_on(env)) {
        const uint8_t *ip = identity_ptr(m, addr, 4);

        if (ip == NULL) {
            return 0;
        }
        return (uint32_t)ip[0] | ((uint32_t)ip[1] << 8) |
               ((uint32_t)ip[2] << 16) | ((uint32_t)ip[3] << 24);
    }
    if (mmu_access(m, env, env->hartid, addr, 4, false, true, false,
                           &host) !=
        LATA_MEM_OK) {
        return 0; /* fetch fault: the dispatcher's own path reports it */
    }
    {
        const uint8_t *p = (const uint8_t *)(uintptr_t)host;

        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
}
#endif /* LATA_MACHINE_NO_FETCH_HOOK */

/* ---- Cache maintenance: DC ZVA, IC IVAU/IALLU ---------------------------
 *
 * The guest code-change epoch: the IC IVAU/IALLU hooks bump it and the
 * embedder's translate context feeds it to the dispatcher as smc_epoch, so
 * the next dispatch drops the TB cache and arena (the wholesale
 * invalidation is deliberate - a per-VA span drop needs the TB range
 * index, which does not exist yet).
 */
static volatile uint64_t g_machine_smc_epoch;

uint64_t lata_machine_smc_epoch(void)
{
    return __atomic_load_n(&g_machine_smc_epoch, __ATOMIC_ACQUIRE);
}

/* ZVA's line: what DCZID_EL0 advertises (BS=64 bytes). */
#define LATA_DC_ZVA_LINE 64u

/* ---- MRS/MSR side effects: the machine's sysreg hooks -------------------
 *
 * The core (target/arm/lata/sysreg-lookup.c) implements the strong
 * helper_lookup_cp_reg / helper_get_cp_reg64 / helper_set_cp_reg64 behind
 * the emitted MSR/MRS helper calls and delegates the registers that are not
 * plain fields to the two hooks below, which the machine overrides here:
 *
 *   SCTLR/TCR/TTBR/MAIR write -> field write (core) + SoftTLB invalidation
 *   TLBI VMALLE1/VAE1/ASIDE1 (+IS) -> lata_machine_tlbi
 *   CNTPCT/CNTVCT/CNTFRQ read  -> the live virtual counter
 *   CNTP_CTL/TVAL/CVAL access  -> the per-CPU timer (side effects kept)
 *
 * WFI is the other machine-visible side effect: helper_lata_wfi marks the
 * hart as waiting; dispatch_once wakes it when a request signals on its
 * GIC interface and delivers the IRQ at the block boundary.
 */

void helper_lata_wfi(CPUARMState *env)
{
    LataMachine *m = g_mmu_machine;

    if (m == NULL || env == NULL || env->hartid >= m->ncpu) {
        return;
    }
    m->cpu[env->hartid].wfi = 1;
}

uint64_t lata_sysreg_read_hook(CPUARMState *env, const char *name)
{
    LataMachine *m = g_mmu_machine;
    LataTimer *t;

    if (m == NULL || name == NULL || env->hartid >= m->ncpu) {
        return 0;
    }
    t = &m->cpu[env->hartid].timer;
    if (strcmp(name, "CNTPCT_EL0") == 0 || strcmp(name, "CNTVCT_EL0") == 0) {
        return lata_timer_read_cntpct(t);
    }
    if (strcmp(name, "CNTFRQ_EL0") == 0) {
        return lata_timer_read_cntfrq(t);
    }
    if (strcmp(name, "CNTP_TVAL_EL0") == 0) {
        return lata_timer_read_tval(t);
    }
    if (strcmp(name, "CNTP_CTL_EL0") == 0) {
        return lata_timer_read_ctl(t);
    }
    if (strcmp(name, "CNTP_CVAL_EL0") == 0) {
        return lata_timer_read_cval(t);
    }
    if (strcmp(name, "CNTV_TVAL_EL0") == 0) {
        return lata_timer_read_tval(&m->cpu[env->hartid].vtimer);
    }
    if (strcmp(name, "CNTV_CTL_EL0") == 0) {
        return lata_timer_read_ctl(&m->cpu[env->hartid].vtimer);
    }
    if (strcmp(name, "CNTV_CVAL_EL0") == 0) {
        return lata_timer_read_cval(&m->cpu[env->hartid].vtimer);
    }
    if (strncmp(name, "TLBI_", 5) == 0) {
        return 0; /* write-only encodings read as zero here */
    }
    if (strncmp(name, "DC_", 3) == 0 || strncmp(name, "IC_", 3) == 0) {
        return 0; /* write-only encodings read as zero here */
    }
    /* CTR_EL0 / DCZID_EL0 and the whole ID space are served by the
     * armv8-base profile in sysreg-lookup.c (single source of truth). */
    return 0;
}

void lata_sysreg_write_hook(CPUARMState *env, const char *name, uint64_t value)
{
    LataMachine *m = g_mmu_machine;

    if (m == NULL || name == NULL || env->hartid >= m->ncpu) {
        return;
    }
    if (strcmp(name, "SCTLR_EL1") == 0 || strcmp(name, "TCR_EL1") == 0 ||
        strcmp(name, "TTBR0_EL1") == 0 || strcmp(name, "TTBR1_EL1") == 0 ||
        strcmp(name, "MAIR_EL1") == 0) {
        /* The core has already written the field; translation inputs
         * changed, so drop this CPU's SoftTLB. */
        g_softtlb_generation[env->hartid]++;
        return;
    }
    if (strcmp(name, "TLBI_VMALLE1") == 0 ||
        strcmp(name, "TLBI_VMALLE1IS") == 0) {
        lata_machine_tlbi(m, env->hartid, LATA_TLBI_VMALLE1, 0);
        return;
    }
    if (strcmp(name, "TLBI_VAE1") == 0 || strcmp(name, "TLBI_VAE1IS") == 0 ||
        strcmp(name, "TLBI_VAAE1") == 0 || strcmp(name, "TLBI_VAAE1IS") == 0) {
        lata_machine_tlbi(m, env->hartid, LATA_TLBI_VAE1, value);
        return;
    }
    if (strcmp(name, "TLBI_ASIDE1") == 0 ||
        strcmp(name, "TLBI_ASIDE1IS") == 0) {
        lata_machine_tlbi(m, env->hartid, LATA_TLBI_ASIDE1, value);
        return;
    }
    /* Cache maintenance. */
    if (strcmp(name, "DC_ZVA") == 0) {
        CPUARMState *e = env;
        uint64_t va = value & ~(uint64_t)(LATA_DC_ZVA_LINE - 1);
        uint32_t i;

        /* Zero the line through the guest MMU, 8 bytes at a time (the
         * checked path; a line may span two pages). */
        for (i = 0; i < LATA_DC_ZVA_LINE; i += 8) {
            uint64_t host = 0;

            if (mmu_access(m, e, e->hartid, va + i, 8, true, false, false,
                           &host) == LATA_MEM_OK) {
                memset((void *)(uintptr_t)host, 0, 8);
            } else {
                /* DC ZVA faults like a store when the VA is not writable;
                 * the checked path reported it - drop the rest of the
                 * line rather than guessing at partial effects. */
                break;
            }
        }
        return;
    }
    if (strcmp(name, "IC_IVAU") == 0 || strcmp(name, "IC_IALLU") == 0) {
        /* Guest instruction patch: the SMC epoch moves, the dispatcher
         * drops its caches before the next TB. */
        __atomic_add_fetch(&g_machine_smc_epoch, 1, __ATOMIC_ACQ_REL);
        return;
    }
    /* DC CVAC/CVAP/CVAU/CIVAC: coherent model, nothing to do. */
    if (strncmp(name, "DC_C", 4) == 0) {
        return;
    }
    {
        LataTimer *t = &m->cpu[env->hartid].timer;

        if (strcmp(name, "CNTP_CVAL_EL0") == 0) {
            lata_timer_write_cval(t, value);
        } else if (strcmp(name, "CNTP_TVAL_EL0") == 0) {
            lata_timer_write_tval(t, (uint32_t)value);
        } else if (strcmp(name, "CNTP_CTL_EL0") == 0) {
            lata_timer_write_ctl(t, (uint32_t)value);
        } else if (strcmp(name, "CNTV_TVAL_EL0") == 0) {
            lata_timer_write_tval(&m->cpu[env->hartid].vtimer,
                                  (uint32_t)value);
        } else if (strcmp(name, "CNTV_CTL_EL0") == 0) {
            lata_timer_write_ctl(&m->cpu[env->hartid].vtimer,
                                 (uint32_t)value);
        } else if (strcmp(name, "CNTV_CVAL_EL0") == 0) {
            lata_timer_write_cval(&m->cpu[env->hartid].vtimer, value);
        }
    }
}

/* ---- The sysreg / TLBI API --------------------------------------------- *//* ---- The sysreg / TLBI API --------------------------------------------- */

void lata_machine_sysreg_write(LataMachine *m, uint32_t cpu, LataSysReg reg,
                               uint64_t value)
{
    CPUARMState *env;

    if (m == NULL || cpu >= m->ncpu) {
        return;
    }
    env = &m->cpu[cpu].env;
    switch (reg) {
    case LATA_SYSREG_SCTLR_EL1:
        env->sctlr_el1 = value;
        break;
    case LATA_SYSREG_TCR_EL1:
        env->tcr_el1 = value;
        break;
    case LATA_SYSREG_TTBR0_EL1:
        env->ttbr0_el1 = value;
        break;
    case LATA_SYSREG_TTBR1_EL1:
        env->ttbr1_el1 = value;
        break;
    case LATA_SYSREG_MAIR_EL1:
        env->mair_el1 = value;
        break;
    default:
        break;
    }
}

uint64_t lata_machine_sysreg_read(LataMachine *m, uint32_t cpu, LataSysReg reg)
{
    if (m == NULL || cpu >= m->ncpu) {
        return 0;
    }
    switch (reg) {
    case LATA_SYSREG_SCTLR_EL1:
        return m->cpu[cpu].env.sctlr_el1;
    case LATA_SYSREG_TCR_EL1:
        return m->cpu[cpu].env.tcr_el1;
    case LATA_SYSREG_TTBR0_EL1:
        return m->cpu[cpu].env.ttbr0_el1;
    case LATA_SYSREG_TTBR1_EL1:
        return m->cpu[cpu].env.ttbr1_el1;
    case LATA_SYSREG_MAIR_EL1:
        return m->cpu[cpu].env.mair_el1;
    default:
        return 0;
    }
}

void lata_machine_tlbi(LataMachine *m, uint32_t cpu, LataTlbiOp op,
                       uint64_t arg)
{
    (void)m;
    (void)op;
    (void)arg;
    if (m == NULL || cpu >= LATA_MACHINE_MAX_CPU) {
        return;
    }
    /* The SoftTLB is tagged by generation: bumping the counter invalidates
     * every entry this CPU filled, whatever the operation's width. */
    g_softtlb_generation[cpu]++;
}

void lata_machine_mmu_ops_enable(LataMachine *m)
{
    if (m == NULL) {
        return;
    }
    g_mmu_machine = m;
    m->mmu_ops_installed = true;
    /* Install now (a context may already be bound) and again on every
     * dispatch: the translate context is created lazily and rebound per
     * hart, so dispatch_once re-applies this after each bind. */
    lata_set_guest_mem_ops(&lata_machine_guest_mem_ops);
}
