/*
 * LATA GIC: the interrupt controller behind the AArch64 boot contract.
 *
 * The model is a GICv2-lite: one distributor, one CPU interface. It gives the
 * LATA boot contract its two architectural interrupt surfaces --
 *
 *   - level-tracked line inputs (devices and the generic timer PPIs), and
 *   - the distributor/CPU-interface register behaviour a guest kernel probes
 *     on boot (CTLR, ISENABLER/ICENABLER, ISPENDR/ICPENDR, PMR, IAR/EOIR),
 *
 * without dragging a full GICv2 implementation into the tree. Register
 * behaviour lives in lata_gic.c; boards wire MMIO ranges to the read32 /
 * write32 decode functions themselves.
 *
 * Pending semantics (documented, because the tests pin them):
 *   - a rising edge on a line latches a pending bit (a pulse is never lost);
 *   - dropping the line does not clear pending (level devices keep their
 *     request latched while masked);
 *   - acknowledge clears pending and raises the active state; if the line is
 *     still high at completion, the request re-latches (GICv2 level rule).
 */

#ifndef LOONGEMU_LATA_GIC_H
#define LOONGEMU_LATA_GIC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LATA_GIC_MAX_IRQ 96
#define LATA_GIC_IRQ_WORDS ((LATA_GIC_MAX_IRQ + 31) / 32)
/* IAR return value when no interrupt is signalled (GICv2 "spurious"). */
#define LATA_GIC_SPURIOUS 1023u
/* Register frame sizes, for boards that map both regions. */
#define LATA_GICD_MMIO_SIZE 0x1000u
#define LATA_GICC_MMIO_SIZE 0x2000u

typedef struct LataGic {
    uint32_t num_irq;
    uint32_t enabled;    /* GICD_CTLR.EnableGroup0 */
    uint32_t cpu_enabled; /* GICC_CTLR.Enable */
    uint32_t enable[LATA_GIC_IRQ_WORDS];  /* per-line enable */
    uint32_t pending[LATA_GIC_IRQ_WORDS]; /* latched request per line */
    uint32_t level[LATA_GIC_IRQ_WORDS];   /* current input level */
    uint32_t active[LATA_GIC_IRQ_WORDS];  /* line being serviced */
    uint8_t priority[LATA_GIC_MAX_IRQ];
    uint8_t running_prio; /* priority of the active interrupt, 0xff = idle */
} LataGic;

typedef struct LataGicAck {
    uint32_t irq;       /* LATA_GIC_SPURIOUS when nothing is signalled */
    uint32_t priority;  /* running priority installed by the ack */
} LataGicAck;

/* Initialise `gic` with `num_irq` line inputs (0 on bad arguments). */
int lata_gic_init(LataGic *gic, uint32_t num_irq);

/* Device-side line input: a rising edge latches pending, a falling edge
 * updates only the tracked level. */
void lata_gic_set_line(LataGic *gic, uint32_t irq, int level);

/*
 * CPU interface: 1 when an enabled, higher-priority-than-running request
 * exists, so the caller may take an IRQ exception.  `acknowledge` claims the
 * best request (lowest priority value wins; ties favour the lowest IRQ id)
 * and moves it to the active state.  `complete` drops the active state and
 * re-latches pending when the line is still asserted.
 */
int lata_gic_has_pending(const LataGic *gic);
LataGicAck lata_gic_acknowledge(LataGic *gic);
void lata_gic_complete(LataGic *gic, uint32_t irq);

/* GICD/GICC register decode; offsets are within each register frame. */
uint32_t lata_gic_distributor_read32(const LataGic *gic, uint64_t offset);
void lata_gic_distributor_write32(LataGic *gic, uint64_t offset, uint32_t val);
uint32_t lata_gic_cpu_read32(const LataGic *gic, uint64_t offset);
void lata_gic_cpu_write32(LataGic *gic, uint64_t offset, uint32_t val);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_GIC_H */
