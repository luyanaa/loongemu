/* AArch64 generic timer (EL1 physical timer). See lata_timer.h. */
#include <string.h>

#include "loongemu/lata_timer.h"

static int timer_condition_met(const LataTimer *t)
{
    return t->now_ticks >= t->cval;
}

int lata_timer_init(LataTimer *t, LataGic *gic, uint32_t cpu, uint32_t irq_id,
                    uint64_t freq_hz)
{
    if (t == NULL || gic == NULL || freq_hz == 0) {
        return 0;
    }
    memset(t, 0, sizeof(*t));
    t->gic = gic;
    t->cpu = cpu;
    t->irq_id = irq_id;
    t->freq_hz = freq_hz;
    t->ctl = LATA_TIMER_CTL_IMASK; /* starts disabled and masked */
    return 1;
}

void lata_timer_advance(LataTimer *t, uint64_t ticks)
{
    if (t == NULL) {
        return;
    }
    t->now_ticks += ticks;
    lata_timer_evaluate(t);
}

void lata_timer_evaluate(LataTimer *t)
{
    int asserted;

    if (t == NULL || t->gic == NULL) {
        return;
    }
    asserted = (t->ctl & LATA_TIMER_CTL_ENABLE) &&
               !(t->ctl & LATA_TIMER_CTL_IMASK) &&
               timer_condition_met(t);
    /* ISTATUS mirrors the gated condition; the line carries it. */
    if (asserted) {
        t->ctl |= LATA_TIMER_CTL_ISTATUS;
    } else {
        t->ctl &= ~LATA_TIMER_CTL_ISTATUS;
    }
    lata_gic_set_line(t->gic, t->cpu, t->irq_id, asserted);
}

uint64_t lata_timer_read_cntpct(const LataTimer *t)
{
    return t == NULL ? 0 : t->now_ticks;
}

uint64_t lata_timer_read_cntfrq(const LataTimer *t)
{
    return t == NULL ? 0 : t->freq_hz;
}

void lata_timer_write_cval(LataTimer *t, uint64_t cval)
{
    if (t == NULL) {
        return;
    }
    t->cval = cval;
    lata_timer_evaluate(t);
}

uint64_t lata_timer_read_cval(const LataTimer *t)
{
    return t == NULL ? 0 : t->cval;
}

void lata_timer_write_tval(LataTimer *t, uint32_t tval)
{
    if (t == NULL) {
        return;
    }
    /* TVAL is a down-counter view of CVAL: CVAL = CNTPCT + TVAL. */
    t->cval = t->now_ticks + (uint64_t)tval;
    lata_timer_evaluate(t);
}

uint32_t lata_timer_read_tval(const LataTimer *t)
{
    uint64_t remaining;

    if (t == NULL) {
        return 0;
    }
    remaining = t->cval > t->now_ticks ? t->cval - t->now_ticks : 0;
    /* Architectural reads of TVAL clamp at 0 and at 2^32-1. */
    return remaining > UINT32_MAX ? UINT32_MAX : (uint32_t)remaining;
}

void lata_timer_write_ctl(LataTimer *t, uint32_t ctl)
{
    if (t == NULL) {
        return;
    }
    /* ISTATUS is read-only; ENABLE and IMASK are writable. */
    t->ctl = (ctl & (LATA_TIMER_CTL_ENABLE | LATA_TIMER_CTL_IMASK)) |
             (t->ctl & LATA_TIMER_CTL_ISTATUS);
    lata_timer_evaluate(t);
}

uint32_t lata_timer_read_ctl(const LataTimer *t)
{
    return t == NULL ? 0 : t->ctl;
}
