#ifndef LOONGEMU_LATA_TIMER_H
#define LOONGEMU_LATA_TIMER_H

#include <stdint.h>

#include "loongemu/lata_gic.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * AArch64 generic timer (EL1 physical timer), the second half of the LATA
 * boot contract.
 *
 * The counter is virtual, not wall-clock: the runtime drives it by calling
 * lata_timer_advance() with however many counter ticks have elapsed, so the
 * behaviour is deterministic and host-testable. CNTFRQ is fixed at init and
 * never changes. A timer whose condition is met holds its PPI line asserted
 * until software changes CTL or CVAL.
 *
 * CTL fields: bit0 ENABLE, bit1 IMASK, bit2 ISTATUS (read-only).
 */
#define LATA_TIMER_CTL_ENABLE  (1u << 0)
#define LATA_TIMER_CTL_IMASK   (1u << 1)
#define LATA_TIMER_CTL_ISTATUS (1u << 2)

typedef struct LataTimer {
    uint64_t freq_hz;     /* architectural CNTFRQ: read-only, fixed at init */
    uint64_t now_ticks;   /* injected virtual counter (CNTPCT) */
    uint64_t cval;        /* CNTP_CVAL */
    uint32_t ctl;         /* CNTP_CTL */
    uint32_t irq_id;      /* PPI/SPI id fed to the GIC */
    uint32_t cpu;         /* processor whose banked interface this timer uses */
    LataGic *gic;         /* line this timer asserts */
} LataTimer;

/* Bind the timer to a GIC line of processor `cpu`. freq_hz is the
 * guest-visible CNTFRQ. */
int lata_timer_init(LataTimer *t, LataGic *gic, uint32_t cpu, uint32_t irq_id,
                    uint64_t freq_hz);

/* Advance the virtual counter by `ticks` and re-evaluate the compare. */
void lata_timer_advance(LataTimer *t, uint64_t ticks);

/* CNTPCT_EL0 read. */
uint64_t lata_timer_read_cntpct(const LataTimer *t);
/* CNTFRQ_EL0 read. */
uint64_t lata_timer_read_cntfrq(const LataTimer *t);

/* CNTP_CVAL_EL0 / CNTP_TVAL_EL0 (TVAL = CVAL - CNTPCT, 32-bit down-counter). */
void lata_timer_write_cval(LataTimer *t, uint64_t cval);
uint64_t lata_timer_read_cval(const LataTimer *t);
void lata_timer_write_tval(LataTimer *t, uint32_t tval);
uint32_t lata_timer_read_tval(const LataTimer *t);

/* CNTP_CTL_EL0: ENABLE/IMASK writable, ISTATUS read-only. */
void lata_timer_write_ctl(LataTimer *t, uint32_t ctl);
uint32_t lata_timer_read_ctl(const LataTimer *t);

/* Re-evaluate the compare against the current counter and drive the line. */
void lata_timer_evaluate(LataTimer *t);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_TIMER_H */
