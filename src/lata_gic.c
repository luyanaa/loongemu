/* LATA GIC (GICv2-lite) model. See include/loongemu/lata_gic.h.
 *
 * Multi-core shape: the SGI/PPI half of the register file (ids 0..31) and the
 * CPU interface are banked per processor; SPIs (ids 32..) live in the shared
 * distributor. A line input therefore names both the interrupt id and the
 * processor whose bank it belongs to. GICD_SGIR (0xf00) is the architected
 * multi-core IPI: filter 0 = target list, 1 = all but the sender, 2 = the
 * sender only; the machine layer routes the wakes after the write.
 */
#include <string.h>

#include "loongemu/lata_gic.h"

#define IRQ_WORD(irq)    ((irq) / 32u)
#define PENDING_BIT(irq) (1u << ((irq) % 32u))

static int irq_in_range(const LataGic *gic, uint32_t irq)
{
    return gic != NULL && irq < gic->num_irq;
}

int lata_gic_init(LataGic *gic, uint32_t num_irq, uint32_t num_cpu)
{
    if (gic == NULL || num_irq == 0 || num_irq > LATA_GIC_MAX_IRQ ||
        num_cpu == 0 || num_cpu > LATA_GIC_MAX_CPU) {
        return 0;
    }
    memset(gic, 0, sizeof(*gic));
    gic->num_irq = num_irq;
    gic->num_cpu = num_cpu;
    for (uint32_t cpu = 0; cpu < num_cpu; cpu++) {
        gic->cpu[cpu].running_prio = 0xffu; /* idle CPU interface */
    }
    return 1;
}

void lata_gic_set_line(LataGic *gic, uint32_t cpu, uint32_t irq, int level)
{
    uint32_t word, bit;

    if (!irq_in_range(gic, irq)) {
        return;
    }
    word = IRQ_WORD(irq);
    bit = PENDING_BIT(irq);
    if (irq < 32u) {
        /* SGI/PPI: banked in the owning processor. */
        if (cpu >= gic->num_cpu) {
            return;
        }
        if (level) {
            gic->cpu[cpu].level_bank |= bit;
            gic->cpu[cpu].pending_bank |= bit;
        } else {
            gic->cpu[cpu].level_bank &= ~bit;
        }
        return;
    }
    if (cpu != 0) {
        return; /* a SPI belongs to the shared distributor, not to a bank */
    }
    if (level) {
        gic->level[word] |= bit;
        gic->pending[word] |= bit;
    } else {
        gic->level[word] &= ~bit;
    }
}

int lata_gic_has_pending(const LataGic *gic, uint32_t cpu)
{
    uint32_t word;

    if (gic == NULL || !gic->enabled) {
        return 0;
    }
    for (word = 0; word < LATA_GIC_IRQ_WORDS; word++) {
        if ((gic->pending[word] & gic->enable[word] & ~gic->active[word]) != 0) {
            return 1;
        }
    }
    /* Banked half: this processor's own SGI/PPI bank. */
    if (cpu < gic->num_cpu) {
        if ((gic->cpu[cpu].pending_bank & gic->cpu[cpu].enable_bank &
             ~gic->cpu[cpu].active_bank) != 0) {
            return 1;
        }
    }
    return 0;
}

/* Best-pending scan: the lowest priority value wins; ties go to the lowest
 * IRQ id, and a banked SGI/PPI of the requesting CPU beats an equal-priority
 * SPI (the bank is scanned first). */
static int best_pending(const LataGic *gic, uint32_t cpu, uint32_t *out_irq)
{
    uint32_t best = LATA_GIC_SPURIOUS;
    uint32_t best_prio = 0x100u;
    uint32_t irq, word, bit;

    /* Banked ids first (0..31), then the shared distributor (32..). */
    if (cpu < gic->num_cpu) {
        for (irq = 0; irq < 32u && irq < gic->num_irq; irq++) {
            word = IRQ_WORD(irq);
            bit = PENDING_BIT(irq);
            if ((gic->cpu[cpu].pending_bank &
                 gic->cpu[cpu].enable_bank & bit) == 0 ||
                (gic->cpu[cpu].active_bank & bit) != 0) {
                continue;
            }
            if (gic->priority[irq] < best_prio ||
                (gic->priority[irq] == best_prio && irq < best)) {
                best = irq;
                best_prio = gic->priority[irq];
            }
        }
    }
    for (irq = 0; irq < gic->num_irq; irq++) {
        if (irq < 32u) {
            continue; /* already scanned the banked half above */
        }
        word = IRQ_WORD(irq);
        bit = PENDING_BIT(irq);
        if ((gic->pending[word] & gic->enable[word] & bit) == 0 ||
            (gic->active[word] & bit) != 0) {
            continue;
        }
        if (gic->priority[irq] < best_prio ||
            (gic->priority[irq] == best_prio && irq < best)) {
            best = irq;
            best_prio = gic->priority[irq];
        }
    }
    if (best == LATA_GIC_SPURIOUS ||
        best_prio > gic->cpu[cpu < gic->num_cpu ? cpu : 0].running_prio) {
        return 0;
    }
    *out_irq = best;
    return 1;
}

LataGicAck lata_gic_acknowledge(LataGic *gic, uint32_t cpu)
{
    LataGicAck ack;
    uint32_t irq, word;

    ack.irq = LATA_GIC_SPURIOUS;
    ack.priority = gic == NULL ? 0xffu : gic->cpu[cpu].running_prio;
    if (gic == NULL || !best_pending(gic, cpu, &irq)) {
        return ack;
    }
    /* Claim: clear the latch, raise the active state, drop the running
     * priority to the claim's. */
    word = IRQ_WORD(irq);
    gic->pending[word] &= ~PENDING_BIT(irq);
    if (irq < 32u) {
        gic->cpu[cpu].pending_bank &= ~PENDING_BIT(irq);
        gic->cpu[cpu].active_bank |= PENDING_BIT(irq);
    } else {
        gic->active[word] |= PENDING_BIT(irq);
    }
    gic->cpu[cpu].running_prio = gic->priority[irq];
    ack.irq = irq;
    ack.priority = gic->cpu[cpu].running_prio;
    return ack;
}

void lata_gic_complete(LataGic *gic, uint32_t cpu, uint32_t irq)
{
    uint32_t word, bit;

    if (!irq_in_range(gic, irq)) {
        return;
    }
    word = IRQ_WORD(irq);
    bit = PENDING_BIT(irq);
    if (irq < 32u) {
        if (cpu >= gic->num_cpu || (gic->cpu[cpu].active_bank & bit) == 0) {
            return;
        }
        gic->cpu[cpu].active_bank &= ~bit;
        if (gic->cpu[cpu].running_prio == gic->priority[irq]) {
            gic->cpu[cpu].running_prio = 0xffu; /* back to idle */
        }
        if (gic->cpu[cpu].level_bank & bit) {
            gic->cpu[cpu].pending_bank |= bit;
        }
    } else {
        if ((gic->active[word] & bit) == 0) {
            return;
        }
        gic->active[word] &= ~bit;
        if (gic->cpu[0].running_prio == gic->priority[irq]) {
            gic->cpu[0].running_prio = 0xffu;
        }
        if (gic->level[word] & bit) {
            gic->pending[word] |= bit;
        }
    }
}

/* ---- GICD/GICC register decode ---------------------------------------
 * Offsets are within each register frame; `cpu` selects the banked CPU
 * interface (banked registers and running priority are per processor).
 *
 * GICD (distributor frame):
 *   0x000 CTLR        0x004 TYPER        0x008 IIDR
 *   0x100 ISENABLER   0x180 ICENABLER
 *   0x200 ISPENDR     0x280 ICPENDR
 *   0x400 IPRIORITYR  (one byte per interrupt)
 *   0x800 ITARGETSR   (read-only: every line targets CPU 0)
 *   0xf00 SGIR        (the multi-core IPI)
 * GICC (CPU interface frame):
 *   0x000 CTLR        0x004 PMR          0x00c RPR
 *   0x008 IAR         0x010 EOIR
 */

uint32_t lata_gic_distributor_read32(const LataGic *gic, uint32_t cpu,
                                     uint64_t offset)
{
    uint32_t val = 0;

    if (gic == NULL || cpu >= gic->num_cpu) {
        return 0;
    }
    switch (offset) {
    case 0x000u: /* CTLR */
        return gic->enabled;
    case 0x004u: /* TYPER: ITLinesNumber */
        return (gic->num_irq + 31u) / 32u - 1u;
    case 0x008u: /* IIDR */
        return 0x4c415441u; /* "LATA" implementer id */
    default:
        break;
    }
    if (offset >= 0x100u && offset < 0x180u) { /* ISENABLER: read enables */
        if (offset < 0x104u) {
            return gic->cpu[cpu].enable_bank; /* word 0: banked SGIs/PPIs */
        }
        val = gic->enable[(offset - 0x100u) / 4u];
        for (uint32_t i = 0; i < 32u; i++) {
            if ((offset - 0x100u) / 4u * 32u + i >= gic->num_irq) {
                val &= ~(1u << i);
            }
        }
        return val;
    }
    if (offset >= 0x180u && offset < 0x200u) { /* ICENABLER reads as enable */
        if (offset < 0x184u) {
            return gic->cpu[cpu].enable_bank;
        }
        return gic->enable[(offset - 0x180u) / 4u];
    }
    if (offset >= 0x200u && offset < 0x280u) { /* ISPENDR: read latches */
        if (offset < 0x204u) {
            return gic->cpu[cpu].pending_bank;
        }
        return gic->pending[(offset - 0x200u) / 4u];
    }
    if (offset >= 0x400u && offset < 0x480u) { /* IPRIORITYR: byte per irq */
        uint32_t base = (uint32_t)(offset - 0x400u);
        for (uint32_t i = 0; i < 4u && base + i < gic->num_irq; i++) {
            val |= (uint32_t)gic->priority[base + i] << (8u * i);
        }
        return val;
    }
    if (offset >= 0x800u && offset < 0x880u) { /* ITARGETSR: all CPU 0 */
        return 0x01010101u;
    }
    return val;
}

void lata_gic_distributor_write32(LataGic *gic, uint32_t cpu, uint64_t offset,
                                  uint32_t val)
{
    if (gic == NULL || cpu >= gic->num_cpu) {
        return;
    }
    switch (offset) {
    case 0x000u: /* CTLR: EnableGroup0 */
        gic->enabled = val & 1u;
        return;
    default:
        break;
    }
    if (offset >= 0x100u && offset < 0x180u) { /* ISENABLER: set enables */
        if (offset < 0x104u) {
            gic->cpu[cpu].enable_bank |= val;
            return;
        }
        gic->enable[(offset - 0x100u) / 4u] |= val;
        return;
    }
    if (offset >= 0x180u && offset < 0x200u) { /* ICENABLER: clear enables */
        if (offset < 0x184u) {
            gic->cpu[cpu].enable_bank &= ~val;
            return;
        }
        gic->enable[(offset - 0x180u) / 4u] &= ~val;
        return;
    }
    if (offset >= 0x200u && offset < 0x280u) { /* ISPENDR: latch requests */
        if (offset < 0x204u) {
            gic->cpu[cpu].pending_bank |= val;
            return;
        }
        gic->pending[(offset - 0x200u) / 4u] |= val;
        return;
    }
    if (offset >= 0x280u && offset < 0x300u) { /* ICPENDR: drop latches */
        if (offset < 0x284u) {
            gic->cpu[cpu].pending_bank &= ~val;
            return;
        }
        gic->pending[(offset - 0x280u) / 4u] &= ~val;
        return;
    }
    if (offset >= 0x400u && offset < 0x480u) { /* IPRIORITYR: byte per irq */
        uint32_t base = (uint32_t)(offset - 0x400u);
        for (uint32_t i = 0; i < 4u && base + i < gic->num_irq; i++) {
            gic->priority[base + i] = (uint8_t)(val >> (8u * i));
        }
        return;
    }
    if (offset == 0xf00u) { /* SGIR: the multi-core IPI path */
        uint32_t filter = (val >> 24) & 3u;
        uint32_t targets = (val >> 16) & 0xffu;
        uint32_t sgiid = val & 0xfu;
        uint32_t target;

        if (sgiid >= gic->num_irq) {
            return;
        }
        for (target = 0; target < gic->num_cpu; target++) {
            if (filter == 0u && (targets & (1u << target)) == 0) {
                continue;
            }
            if (filter == 2u && target != cpu) {
                continue;
            }
            /* filter 1 = all but the sender. */
            gic->cpu[target].pending_bank |= 1u << sgiid;
        }
        return;
    }
    /* ITARGETSR and the rest are read-only or RES0 here. */
}

uint32_t lata_gic_cpu_read32(const LataGic *gic, uint32_t cpu, uint64_t offset)
{
    if (gic == NULL || cpu >= gic->num_cpu) {
        return 0;
    }
    switch (offset) {
    case 0x000u: /* CTLR */
        return gic->cpu[cpu].cpu_enabled;
    case 0x004u: /* PMR */
        return 0xffu;
    case 0x00cu: /* RPR: running priority */
        return gic->cpu[cpu].running_prio;
    default:
        /* IAR/EOIR are wired to acknowledge/complete by the board. */
        break;
    }
    return 0;
}

void lata_gic_cpu_write32(LataGic *gic, uint32_t cpu, uint64_t offset,
                          uint32_t val)
{
    if (gic == NULL || cpu >= gic->num_cpu) {
        return;
    }
    switch (offset) {
    case 0x000u: /* CTLR */
        gic->cpu[cpu].cpu_enabled = val & 1u;
        break;
    case 0x010u: /* EOIR: the written value is the acked IRQ id */
        lata_gic_complete(gic, cpu, val & 0x3ffu);
        break;
    default:
        break;
    }
}
