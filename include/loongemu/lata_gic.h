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
#define LATA_GIC_MAX_CPU 4
#define LATA_GIC_IRQ_WORDS ((LATA_GIC_MAX_IRQ + 31) / 32)
/* IAR return value when no interrupt is signalled (GICv2 "spurious"). */
#define LATA_GIC_SPURIOUS 1023u
/* Register frame sizes, for boards that map both regions. */
#define LATA_GICD_MMIO_SIZE 0x1000u
#define LATA_GICC_MMIO_SIZE 0x2000u
/* GICC register offsets (architected GICv2 layout). */
#define LATA_GICC_CTLR  0x000u
#define LATA_GICC_PMR   0x004u
#define LATA_GICC_BPR   0x008u
#define LATA_GICC_IAR   0x00cu
#define LATA_GICC_EOIR  0x010u
#define LATA_GICC_RPR   0x014u
#define LATA_GICC_HPPIR 0x018u

/*
 * Per-CPU (banked) interface state. In GICv2 the SGI/PPI half of the
 * register file (ids 0..31) is banked per processor; SPIs (32..) live in the
 * shared distributor. A multi-core machine therefore routes a PPI through the
 * cpu[] bank of the line's owning processor.
 */
typedef struct LataGicCpu {
    uint32_t enable_bank;  /* SGIs/PPIs 0..31 (GICD_ISENABLER word 0) */
    uint32_t pending_bank; /* latched requests for ids 0..31 */
    uint32_t level_bank;   /* current input level, ids 0..31 */
    uint32_t active_bank;  /* ids 0..31 being serviced */
    uint32_t cpu_enabled;  /* GICC_CTLR.Enable */
    uint8_t running_prio;  /* idle = 0xff */
    uint8_t pmr;           /* GICC_PMR: signal only priorities < pmr */
    uint8_t bpr;           /* GICC_BPR: binary point for pre-emption */
} LataGicCpu;

typedef struct LataGic {
    uint32_t num_irq;
    uint32_t num_cpu;
    uint32_t enabled;    /* GICD_CTLR.EnableGroup0 */
    uint32_t enable[LATA_GIC_IRQ_WORDS];  /* SPI enables (ids 32..) */
    uint32_t pending[LATA_GIC_IRQ_WORDS]; /* latched requests, ids 32.. */
    uint32_t level[LATA_GIC_IRQ_WORDS];   /* current input level, ids 32.. */
    uint32_t active[LATA_GIC_IRQ_WORDS];  /* ids 32.. being serviced */
    uint8_t priority[LATA_GIC_MAX_IRQ];
    uint8_t itargets[LATA_GIC_MAX_IRQ];   /* SPI target mask, one bit per CPU */
    LataGicCpu cpu[LATA_GIC_MAX_CPU];
} LataGic;

typedef struct LataGicAck {
    uint32_t irq;       /* LATA_GIC_SPURIOUS when nothing is signalled */
    uint32_t priority;  /* running priority installed by the ack */
} LataGicAck;

/* Initialise `gic` with `num_irq` line inputs and `num_cpu` interfaces
 * (0 on bad arguments). */
int lata_gic_init(LataGic *gic, uint32_t num_irq, uint32_t num_cpu);

/*
 * Device-side line input. For ids < 32 (SGI/PPI) `cpu` is the owning
 * processor; for SPIs (32..) `cpu` is ignored. A rising edge latches pending,
 * a falling edge updates only the tracked level.
 */
void lata_gic_set_line(LataGic *gic, uint32_t cpu, uint32_t irq, int level);

/*
 * CPU interface of processor `cpu`: 1 when an enabled, higher-priority-than-
 * running request exists there, so the caller may take an IRQ exception.
 * `acknowledge` claims the best request (lowest priority value wins; ties
 * favour the lowest IRQ id, scanning that CPU's banked ids first) and moves it
 * to the active state. `complete` drops the active state and re-latches
 * pending when the line is still asserted.
 */
int lata_gic_has_pending(const LataGic *gic, uint32_t cpu);
LataGicAck lata_gic_acknowledge(LataGic *gic, uint32_t cpu);
void lata_gic_complete(LataGic *gic, uint32_t cpu, uint32_t irq);

/* GICD/GICC register decode; offsets are within each register frame. The
 * banked registers and the CPU interface take the requesting processor. */
uint32_t lata_gic_distributor_read32(const LataGic *gic, uint32_t cpu,
                                     uint64_t offset);
void lata_gic_distributor_write32(LataGic *gic, uint32_t cpu, uint64_t offset,
                                  uint32_t val);
uint32_t lata_gic_cpu_read32(const LataGic *gic, uint32_t cpu,
                             uint64_t offset);
void lata_gic_cpu_write32(LataGic *gic, uint32_t cpu, uint64_t offset,
                          uint32_t val);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_GIC_H */
