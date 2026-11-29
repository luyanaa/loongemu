/* LATA GIC (GICv2-lite) model. See include/loongemu/lata_gic.h. */
#include <string.h>

#include "loongemu/lata_gic.h"

#define IRQ_WORD(irq)   ((irq) / 32u)
#define PENDING_BIT(irq) (1u << ((irq) % 32u))

static int irq_in_range(const LataGic *gic, uint32_t irq)
{
    return gic != NULL && irq < gic->num_irq;
}

int lata_gic_init(LataGic *gic, uint32_t num_irq)
{
    if (gic == NULL || num_irq == 0 || num_irq > LATA_GIC_MAX_IRQ) {
        return 0;
    }
    memset(gic, 0, sizeof(*gic));
    gic->num_irq = num_irq;
    gic->running_prio = 0xffu; /* idle CPU interface: priority 0xff */
    return 1;
}

void lata_gic_set_line(LataGic *gic, uint32_t irq, int level)
{
    uint32_t word, bit;

    if (!irq_in_range(gic, irq)) {
        return;
    }
    word = IRQ_WORD(irq);
    bit = PENDING_BIT(irq);
    if (level) {
        gic->level[word] |= bit;
        gic->pending[word] |= bit;
    } else {
        gic->level[word] &= ~bit;
    }
}

int lata_gic_has_pending(const LataGic *gic)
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
    return 0;
}

/* Best-pending scan: the lowest priority value wins; ties go to the lowest
 * IRQ id, matching the GICv2 arbitration order. */
static int best_pending(const LataGic *gic, uint32_t *out_irq)
{
    uint32_t best = LATA_GIC_SPURIOUS;
    uint32_t best_prio = 0x100u;
    uint32_t irq, word, bit;

    for (irq = 0; irq < gic->num_irq; irq++) {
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
    if (best == LATA_GIC_SPURIOUS || best_prio > gic->running_prio) {
        return 0;
    }
    *out_irq = best;
    return 1;
}

LataGicAck lata_gic_acknowledge(LataGic *gic)
{
    LataGicAck ack;
    uint32_t irq;

    ack.irq = LATA_GIC_SPURIOUS;
    ack.priority = gic == NULL ? 0xffu : gic->running_prio;
    if (!best_pending(gic, &irq)) {
        return ack;
    }
    /* Claim: clear the latch, raise the active state, drop the running
     * priority to the claim's. */
    gic->pending[IRQ_WORD(irq)] &= ~PENDING_BIT(irq);
    gic->active[IRQ_WORD(irq)] |= PENDING_BIT(irq);
    gic->running_prio = gic->priority[irq];
    ack.irq = irq;
    ack.priority = gic->running_prio;
    return ack;
}

void lata_gic_complete(LataGic *gic, uint32_t irq)
{
    uint32_t word, bit;

    if (!irq_in_range(gic, irq)) {
        return;
    }
    word = IRQ_WORD(irq);
    bit = PENDING_BIT(irq);
    if ((gic->active[word] & bit) == 0) {
        return;
    }
    gic->active[word] &= ~bit;
    if (gic->running_prio == gic->priority[irq]) {
        gic->running_prio = 0xffu; /* back to the idle priority */
    }
    /* Level rule: a line still asserted re-latches its request. */
    if ((gic->level[word] & bit) != 0) {
        gic->pending[word] |= bit;
    }
}

/* ---- GICD register decode --------------------------------------------
 * Offsets are within the distributor frame. Grouped registers are word
 * arrays at 32 interrupts per word:
 *
 *   0x000 CTLR        0x004 TYPER        0x008 IIDR
 *   0x100 ISENABLER   0x180 ICENABLER
 *   0x200 ISPENDR     0x280 ICPENDR
 *   0x400 IPRIORITYR  (one byte per interrupt)
 *   0x800 ITARGETSR   (read-only: every line targets CPU 0)
 */

uint32_t lata_gic_distributor_read32(const LataGic *gic, uint64_t offset)
{
    uint32_t val = 0, i;

    if (gic == NULL) {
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
        val = gic->enable[(offset - 0x100u) / 4u];
        /* Mask bits beyond the implemented range. */
        for (i = 0; i < 32u; i++) {
            if ((offset - 0x100u) / 4u * 32u + i >= gic->num_irq) {
                val &= ~(1u << i);
            }
        }
        return val;
    }
    if (offset >= 0x200u && offset < 0x280u) { /* ISPENDR: read latches */
        return gic->pending[(offset - 0x200u) / 4u];
    }
    if (offset >= 0x400u && offset < 0x480u) { /* IPRIORITYR: byte per irq */
        uint32_t base = (uint32_t)(offset - 0x400u);
        for (i = 0; i < 4u && base + i < gic->num_irq; i++) {
            val |= (uint32_t)gic->priority[base + i] << (8u * i);
        }
        return val;
    }
    if (offset >= 0x800u && offset < 0x880u) { /* ITARGETSR: all CPU 0 */
        return 0x01010101u;
    }
    return val;
}

void lata_gic_distributor_write32(LataGic *gic, uint64_t offset, uint32_t val)
{
    if (gic == NULL) {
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
        gic->enable[(offset - 0x100u) / 4u] |= val;
        return;
    }
    if (offset >= 0x180u && offset < 0x200u) { /* ICENABLER: clear enables */
        gic->enable[(offset - 0x180u) / 4u] &= ~val;
        return;
    }
    if (offset >= 0x200u && offset < 0x280u) { /* ISPENDR: latch requests */
        gic->pending[(offset - 0x200u) / 4u] |= val;
        return;
    }
    if (offset >= 0x280u && offset < 0x300u) { /* ICPENDR: drop latches */
        gic->pending[(offset - 0x280u) / 4u] &= ~val;
        return;
    }
    if (offset >= 0x400u && offset < 0x480u) { /* IPRIORITYR: byte per irq */
        uint32_t base = (uint32_t)(offset - 0x400u), i;
        for (i = 0; i < 4u && base + i < gic->num_irq; i++) {
            gic->priority[base + i] = (uint8_t)(val >> (8u * i));
        }
        return;
    }
    /* ITARGETSR and the rest are read-only or RES0 here. */
}

/* ---- GICC register decode --------------------------------------------- */

uint32_t lata_gic_cpu_read32(const LataGic *gic, uint64_t offset)
{
    if (gic == NULL) {
        return 0;
    }
    switch (offset) {
    case 0x000u: /* CTLR */
        return gic->cpu_enabled;
    case 0x004u: /* PMR */
        return 0xffu;
    case 0x00cu: /* RPR: running priority */
        return gic->running_prio;
    default:
        /* IAR/EOIR are wired to acknowledge/complete by the board. */
        break;
    }
    return 0;
}

void lata_gic_cpu_write32(LataGic *gic, uint64_t offset, uint32_t val)
{
    if (gic == NULL) {
        return;
    }
    switch (offset) {
    case 0x000u: /* CTLR */
        gic->cpu_enabled = val & 1u;
        break;
    case 0x010u: /* EOIR: the written value is the acked IRQ id */
        lata_gic_complete(gic, val & 0x3ffu);
        break;
    default:
        break;
    }
}
