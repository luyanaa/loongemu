/* LATA AIC: Apple's interrupt controller. See loongemu/lata_aic.h. */
#include <string.h>

#include "loongemu/lata_aic.h"

int lata_aic_init(LataAic *aic, uint32_t num_irq)
{
    if (aic == NULL) {
        return 0;
    }
    memset(aic, 0, sizeof(*aic));
    if (num_irq == 0u) {
        return 0;
    }
    aic->num_irq = num_irq > LATA_AIC_MAX_IRQ ? LATA_AIC_MAX_IRQ : num_irq;
    return 1;
}

static int irq_valid(const LataAic *aic, uint32_t irq)
{
    return aic != NULL && irq < aic->num_irq;
}

static uint32_t bit_of(uint32_t irq)
{
    return 1u << (irq & 31u);
}

static uint32_t word_of(uint32_t irq)
{
    return irq >> 5;
}

void lata_aic_set_line(LataAic *aic, uint32_t irq, int level)
{
    uint32_t w, b;

    if (!irq_valid(aic, irq)) {
        return;
    }
    w = word_of(irq);
    b = bit_of(irq);
    if (level) {
        if ((aic->level[w] & b) == 0u) {
            /* A rising edge latches unless the line is masked; a masked
             * line keeps only its level, and MASK_CLR resamples it. */
            if ((aic->masked[w] & b) == 0u) {
                aic->pending[w] |= b;
            }
        }
        aic->level[w] |= b;
    } else {
        aic->level[w] &= ~b;
    }
}

int lata_aic_has_pending(const LataAic *aic)
{
    uint32_t w;

    if (aic == NULL || (aic->control & 1u) == 0u) {
        return 0;
    }
    for (w = 0; w < LATA_AIC_IRQ_WORDS; w++) {
        /* Every writer masks its bank to num_irq, so a bit in `live` is
         * always a line that exists. */
        if (((aic->pending[w] | aic->sw[w]) & ~aic->masked[w]) != 0u) {
            return 1;
        }
    }
    return 0;
}

uint32_t lata_aic_acknowledge(LataAic *aic)
{
    uint32_t w;

    if (!lata_aic_has_pending(aic)) {
        return 0;
    }
    /* Lowest line id first: one arbitration point for hardware requests and
     * software ones alike. */
    for (w = 0; w < LATA_AIC_IRQ_WORDS; w++) {
        uint32_t live = (aic->pending[w] | aic->sw[w]) & ~aic->masked[w];

        if (live != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctz(live);
            uint32_t irq = w * 32u + bit;

            aic->pending[w] &= ~(1u << bit);
            aic->sw[w] &= ~(1u << bit);      /* the ack consumes the request */
            aic->masked[w] |= 1u << bit;     /* auto-mask until MASK_CLR */
            aic->acked++;
            return LATA_AIC_EVENT_PREFIX | irq;
        }
    }
    return 0;
}

void lata_aic_complete(LataAic *aic, uint32_t irq)
{
    uint32_t w, b;

    if (!irq_valid(aic, irq)) {
        return;
    }
    w = word_of(irq);
    b = bit_of(irq);
    aic->masked[w] &= ~b;
    /* The resample point: a line still asserted re-latches, a line that
     * dropped stays quiet. */
    if ((aic->level[w] & b) != 0u) {
        aic->pending[w] |= b;
    }
}

static uint32_t bank_read(const uint32_t *bank, uint32_t num_irq,
                          uint64_t offset)
{
    uint32_t word = (uint32_t)(offset >> 2);
    uint32_t first = word * 32u;

    if (first >= num_irq) {
        return 0u;             /* past the line count: reads as zero */
    }
    if (first + 32u > num_irq) {
        uint32_t keep = num_irq - first;

        return bank[word] & ((keep >= 32u) ? 0xffffffffu
                                           : ((1u << keep) - 1u));
    }
    return bank[word];
}

uint32_t lata_aic_read32(const LataAic *aic, uint64_t offset)
{
    if (aic == NULL) {
        return 0u;
    }
    if (offset == LATA_AIC_REVISION) {
        return LATA_AIC_REVISION_VALUE;
    }
    if (offset == LATA_AIC_INFO1) {
        return aic->num_irq;
    }
    if (offset == LATA_AIC_INFO3) {
        return LATA_AIC_CAPACITY_VALUE;
    }
    if (offset == LATA_AIC_CONTROL) {
        return aic->control;
    }
    if (offset >= LATA_AIC_EVENT && offset < LATA_AIC_EVENT + 4u) {
        /* Reading EVENT acknowledges; the value names die 0 and the
         * hardware type above the line id. */
        return lata_aic_acknowledge((LataAic *)aic);
    }
    if (offset >= LATA_AIC_SW_SET && offset < LATA_AIC_SW_SET +
        LATA_AIC_BANK_SIZE) {
        return bank_read(aic->pending, aic->num_irq,
                         offset - LATA_AIC_SW_SET);
    }
    if (offset >= LATA_AIC_SW_CLEAR && offset < LATA_AIC_SW_CLEAR +
        LATA_AIC_BANK_SIZE) {
        return 0u;             /* write-only bank */
    }
    if (offset >= LATA_AIC_MASK_CLEAR && offset < LATA_AIC_MASK_CLEAR +
        LATA_AIC_BANK_SIZE) {
        return 0u;             /* write-only bank */
    }
    if (offset >= LATA_AIC_MASK_SET && offset < LATA_AIC_MASK_SET +
        LATA_AIC_BANK_SIZE) {
        return bank_read(aic->masked, aic->num_irq,
                         offset - LATA_AIC_MASK_SET);
    }
    if (offset >= LATA_AIC_LEVEL && offset < LATA_AIC_LEVEL +
        LATA_AIC_BANK_SIZE) {
        /* The live line levels: the read-only bank the guest resamples. */
        return bank_read(aic->level, aic->num_irq, offset - LATA_AIC_LEVEL);
    }
    if (offset >= LATA_AIC_TARGET && offset < LATA_AIC_SW_SET) {
        return 0u;             /* destinations are implied per CPU */
    }
    return 0u;
}

static void bank_write(uint32_t *bank, uint32_t num_irq, uint64_t offset,
                       uint32_t value)
{
    uint32_t word = (uint32_t)(offset >> 2);
    uint32_t first = word * 32u;

    if (first >= num_irq) {
        return;
    }
    if (first + 32u > num_irq) {
        uint32_t keep = num_irq - first;

        value &= (keep >= 32u) ? 0xffffffffu : ((1u << keep) - 1u);
    }
    bank[word] |= value;
}

void lata_aic_write32(LataAic *aic, uint64_t offset, uint32_t value)
{
    if (aic == NULL) {
        return;
    }
    if (offset == LATA_AIC_CONTROL) {
        aic->control = value & 1u;
        return;
    }
    if (offset >= LATA_AIC_SW_SET && offset < LATA_AIC_SW_SET +
        LATA_AIC_BANK_SIZE) {
        bank_write(aic->sw, aic->num_irq, offset - LATA_AIC_SW_SET, value);
        return;
    }
    if (offset >= LATA_AIC_SW_CLEAR && offset < LATA_AIC_SW_CLEAR +
        LATA_AIC_BANK_SIZE) {
        uint32_t w = (uint32_t)((offset - LATA_AIC_SW_CLEAR) >> 2);

        if (w < LATA_AIC_IRQ_WORDS) {
            aic->sw[w] &= ~value;
        }
        return;
    }
    if (offset >= LATA_AIC_MASK_SET && offset < LATA_AIC_MASK_SET +
        LATA_AIC_BANK_SIZE) {
        bank_write(aic->masked, aic->num_irq, offset - LATA_AIC_MASK_SET,
                   value);
        return;
    }
    if (offset >= LATA_AIC_MASK_CLEAR && offset < LATA_AIC_MASK_CLEAR +
        LATA_AIC_BANK_SIZE) {
        uint32_t w = (uint32_t)((offset - LATA_AIC_MASK_CLEAR) >> 2);

        if (w >= LATA_AIC_IRQ_WORDS) {
            return;
        }
        /* Completion: unmask each named line and resample it. */
        while (value != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctz(value);

            lata_aic_complete(aic, w * 32u + bit);
            value &= value - 1u;
        }
        return;
    }
    /* TARGET, LEVEL (read-only) and EVENT writes are accepted and dropped. */
}
