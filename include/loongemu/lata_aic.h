/*
 * LATA AIC: Apple's interrupt controller, the one a Darwin kernel binds to.
 *
 * A Darwin guest does not look for a GIC (src/lata_gic.c serves the SBSA
 * kernel); its IRQ path binds an `apple,aic` node and drives that register
 * file.  The shape modelled here is the measured AIC3 one (Snapintosh,
 * compat/aic.c and aic.h): a flat per-die bank, one 0x40000 window, 1280
 * real lines over a 4096-slot capacity.
 *
 *   +0x0000  revision        0x0a                        (read-only)
 *   +0x0004  line count      1280                        (read-only)
 *   +0x000c  capacity        0x01001000: 1 die, 4096 slots
 *   +0x0014  control         bit 0 enables delivery
 *   +0x10000 target bank     reads 0 (destinations are implied per CPU)
 *   +0x14000 bank 0  SW set  write: latch a software request
 *   +0x14200 bank 1  SW clr  write: drop a software request
 *   +0x14400 bank 2  MASK_CLR write: unmask *and* complete delivery
 *   +0x14600 bank 3  MASK_SET write: mask
 *   +0x14800 bank 4  LEVEL   read: the current line levels (read-only)
 *   +0x14a00 EVENT           read: acknowledge; 0x10000 | line, die 0,
 *                            hardware type 1
 *
 * The delivery contract, which is the part that differs from a GIC: reading
 * EVENT acknowledges, auto-masks the source and consumes the software
 * request, and there is no separate EOI -- the guest writes MASK_CLR to
 * complete, and that write is also the resample point: a line still asserted
 * re-latches, a line that dropped stays quiet (the IRQ-forward rule measured
 * on real hardware).
 *
 * Banks are 0x200 bytes each (4096 bits, matching the per-die capacity); line
 * n is bit n%32 of word n/32 within its bank.  Lines past `num_irq` read 0.
 */
#ifndef LOONGEMU_LATA_AIC_H
#define LOONGEMU_LATA_AIC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LATA_AIC_MAX_IRQ 1280u
#define LATA_AIC_IRQ_WORDS ((LATA_AIC_MAX_IRQ + 31u) / 32u)
#define LATA_AIC_MMIO_SIZE 0x40000u

#define LATA_AIC_REVISION      0x0000u
#define LATA_AIC_INFO1         0x0004u   /* the line count */
#define LATA_AIC_INFO3         0x000cu   /* the capacity word */
#define LATA_AIC_CONTROL       0x0014u

#define LATA_AIC_TARGET        0x10000u
#define LATA_AIC_SW_SET        0x14000u
#define LATA_AIC_SW_CLEAR      0x14200u
#define LATA_AIC_MASK_CLEAR    0x14400u
#define LATA_AIC_MASK_SET      0x14600u
#define LATA_AIC_LEVEL         0x14800u
#define LATA_AIC_EVENT         0x14a00u
#define LATA_AIC_BANK_SIZE     0x200u

/* The measured values: revision 10, capacity 1 die over 4096 slots. */
#define LATA_AIC_REVISION_VALUE 0x0000000au
#define LATA_AIC_CAPACITY_VALUE 0x01001000u
/* An EVENT read names the die and the hardware type above the line id. */
#define LATA_AIC_EVENT_PREFIX   0x00010000u

typedef struct LataAic {
    uint32_t num_irq;
    uint32_t control;                       /* bit 0: delivery enabled */
    uint32_t sw[LATA_AIC_IRQ_WORDS];        /* software requests */
    uint32_t pending[LATA_AIC_IRQ_WORDS];   /* latched, hardware */
    uint32_t masked[LATA_AIC_IRQ_WORDS];    /* delivery masked */
    uint32_t level[LATA_AIC_IRQ_WORDS];     /* current input level */
    uint32_t acked;                         /* acknowledgements served */
} LataAic;

/* Initialise with `num_irq` lines (clamped to LATA_AIC_MAX_IRQ); 0 on bad
 * arguments, 1 otherwise. */
int lata_aic_init(LataAic *aic, uint32_t num_irq);

/* Device-side line input: a rising edge on an unmasked line latches a
 * request; a falling edge only updates the tracked level. */
void lata_aic_set_line(LataAic *aic, uint32_t irq, int level);

/* 1 when a request is deliverable (control enabled, not masked). */
int lata_aic_has_pending(const LataAic *aic);

/*
 * Acknowledge the lowest deliverable line: clears its request, auto-masks it
 * and returns the EVENT value (prefix | line).  Returns 0 when nothing is
 * pending -- the guest sees an empty window, not a spurious line id, so it
 * can tell "nothing yet" from "line 0".
 */
uint32_t lata_aic_acknowledge(LataAic *aic);

/* Complete delivery of `irq` (the guest's MASK_CLR write): unmask and
 * resample -- a still-asserted line re-latches. */
void lata_aic_complete(LataAic *aic, uint32_t irq);

/* Register decode over the 0x40000 window. */
uint32_t lata_aic_read32(const LataAic *aic, uint64_t offset);
void lata_aic_write32(LataAic *aic, uint64_t offset, uint32_t value);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_AIC_H */
