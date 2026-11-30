/*
 * The Apple device models behind the vmapple tree: the AIC, the watchdog
 * window and the console sink both UART paths feed.
 *
 * The AIC contract is the measured AIC3 one -- EVENT acknowledges and
 * auto-masks, MASK_CLR completes and resamples, there is no separate EOI.
 * Those are the checks that matter: a guest that completes a delivery and
 * sees a still-asserted line must get the request back, and one whose line
 * dropped must not.
 */
#include <stdio.h>
#include <string.h>

#include "loongemu/lata_aic.h"
#include "loongemu/lata_console.h"
#include "loongemu/lata_wdt.h"

static int checks;
static int failures;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("lata_apple: FAIL %s\n", msg);                            \
        }                                                                    \
    } while (0)

static void check_aic(void)
{
    static LataAic aic;

    CHECK(lata_aic_init(&aic, LATA_AIC_MAX_IRQ) == 1, "the AIC initialises");
    CHECK(lata_aic_init(NULL, 8) == 0, "a NULL AIC is refused");

    /* The identification words a driver reads first. */
    CHECK(lata_aic_read32(&aic, LATA_AIC_REVISION) == 0xau,
          "the revision reads 10");
    CHECK(lata_aic_read32(&aic, LATA_AIC_INFO1) == LATA_AIC_MAX_IRQ,
          "the line count is the configured one");
    CHECK(lata_aic_read32(&aic, LATA_AIC_INFO3) == 0x01001000u,
          "the capacity names one die over 4096 slots");
    CHECK(lata_aic_read32(&aic, LATA_AIC_CONTROL) == 0u,
          "delivery starts disabled");

    /* A line raised while disabled stays pending but is not deliverable. */
    lata_aic_set_line(&aic, 40u, 1);
    CHECK(lata_aic_has_pending(&aic) == 0,
          "a disabled controller signals nothing");
    lata_aic_write32(&aic, LATA_AIC_CONTROL, 1u);
    CHECK(lata_aic_has_pending(&aic) == 1,
          "enabling delivery surfaces the latched request");

    /* EVENT acknowledges, auto-masks and names die 0 / type 1. */
    {
        uint32_t event = lata_aic_read32(&aic, LATA_AIC_EVENT);

        CHECK(event == (LATA_AIC_EVENT_PREFIX | 40u),
              "EVENT returns the prefix and the line id");
        CHECK(lata_aic_has_pending(&aic) == 0,
              "the acknowledgement auto-masks the source");
        CHECK((lata_aic_read32(&aic, LATA_AIC_MASK_SET + 4u) & (1u << 8)) != 0u,
              "the mask bank shows the auto-mask");
        CHECK(aic.acked == 1u, "the acknowledgement is counted");
    }

    /* The line is still asserted: completing it re-latches (the resample
     * rule), so the guest is not left deaf to an edge it never saw. */
    lata_aic_write32(&aic, LATA_AIC_MASK_CLEAR + 4u, 1u << 8);
    CHECK(lata_aic_has_pending(&aic) == 1,
          "a still-asserted line re-latches on completion");
    CHECK(lata_aic_read32(&aic, LATA_AIC_LEVEL + 4u) & (1u << 8),
          "the level bank reports the live line");

    /* Now let the line drop and complete the second delivery: it stays
     * quiet. */
    (void)lata_aic_read32(&aic, LATA_AIC_EVENT);
    lata_aic_set_line(&aic, 40u, 0);
    lata_aic_write32(&aic, LATA_AIC_MASK_CLEAR + 4u, 1u << 8);
    CHECK(lata_aic_has_pending(&aic) == 0,
          "a dropped line stays quiet after completion");
    CHECK((lata_aic_read32(&aic, LATA_AIC_LEVEL + 4u) & (1u << 8)) == 0u,
          "the level bank follows the line down");

    /* Software requests: SW_SET latches, the ack consumes, SW_CLEAR drops. */
    lata_aic_write32(&aic, LATA_AIC_SW_SET, 1u << 3);
    CHECK(lata_aic_has_pending(&aic) == 1, "a software request is deliverable");
    CHECK(lata_aic_read32(&aic, LATA_AIC_EVENT) ==
              (LATA_AIC_EVENT_PREFIX | 3u),
          "the ack serves the software line");
    lata_aic_write32(&aic, LATA_AIC_MASK_CLEAR, 1u << 3);
    CHECK(lata_aic_has_pending(&aic) == 0,
          "completing a software request does not re-latch it");
    lata_aic_write32(&aic, LATA_AIC_SW_SET, 1u << 5);
    lata_aic_write32(&aic, LATA_AIC_SW_CLEAR, 1u << 5);
    CHECK(lata_aic_has_pending(&aic) == 0, "SW_CLEAR drops the request");

    /* The target bank reads zero; lines past the count read zero. */
    CHECK(lata_aic_read32(&aic, LATA_AIC_TARGET) == 0u,
          "the target bank reads zero");
    CHECK(lata_aic_read32(&aic, LATA_AIC_LEVEL + 0x100u) == 0u,
          "lines past the count read zero");

    /* A second, smaller controller accepts only its own lines. */
    {
        static LataAic small;

        CHECK(lata_aic_init(&small, 32u) == 1, "a 32-line AIC initialises");
        lata_aic_set_line(&small, 33u, 1);
        CHECK(lata_aic_has_pending(&small) == 0,
              "a line past the count is ignored");
        lata_aic_set_line(&small, 31u, 1);
        CHECK(lata_aic_read32(&small, LATA_AIC_INFO1) == 32u,
              "the line count is what was asked for");
    }
}

static void check_wdt(void)
{
    static LataWdt wdt;

    lata_wdt_init(&wdt);
    CHECK(lata_wdt_read32(&wdt, LATA_WDT_REG_10) == 0u,
          "the watchdog window starts zeroed");
    CHECK(lata_wdt_read32(&wdt, LATA_WDT_DISABLE) == 0u,
          "the disable register starts zeroed");

    /* The three writes a driver makes, and the disable in particular. */
    lata_wdt_write32(&wdt, LATA_WDT_REG_10, 0x00001000u);
    lata_wdt_write32(&wdt, LATA_WDT_REG_14, 0x80000000u);
    lata_wdt_write32(&wdt, LATA_WDT_DISABLE, 0x1u);
    CHECK(wdt.writes == 3u, "three writes reach the window");
    CHECK(lata_wdt_read32(&wdt, LATA_WDT_REG_10) == 0x1000u,
          "the window echoes what was written");
    CHECK(wdt.disable == 1u,
          "the write to 0x1c is the one the driver always makes");
    CHECK(lata_wdt_bites(&wdt) == 0, "the model never bites");

    /* Unaligned and out-of-range offsets are dropped, not faulted. */
    lata_wdt_write32(&wdt, 2u, 0xdeadbeefu);
    lata_wdt_write32(&wdt, LATA_WDT_MMIO_SIZE, 0xdeadbeefu);
    CHECK(lata_wdt_read32(&wdt, 2u) == 0u && wdt.writes == 3u,
          "an unaligned write is dropped");
}

static void check_console(void)
{
    static LataConsole console;
    uint8_t byte = 0;

    lata_console_init(&console);
    CHECK(lata_console_pending(&console) == 0u, "the console starts empty");
    lata_console_write_u32(&console, 'h');
    lata_console_write_u32(&console, 'i' | 0xffffff00u); /* high bits ignored */
    CHECK(lata_console_pending(&console) == 2u, "two bytes are pending");
    CHECK(lata_console_read_byte(&console, &byte) == 1 && byte == 'h',
          "the first byte is the first written");
    CHECK(lata_console_read_byte(&console, &byte) == 1 && byte == 'i',
          "the second byte too");
    CHECK(lata_console_read_byte(&console, &byte) == 0,
          "an empty ring reports nothing");

    /* The ring is lossy on purpose, and counts what it lost. */
    for (uint32_t i = 0; i < LATA_CONSOLE_RING + 8u; i++) {
        lata_console_write_byte(&console, (uint8_t)('a' + (i % 26u)));
    }
    CHECK(console.dropped == 9u,
          "a full ring drops exactly what it cannot hold");
    CHECK(lata_console_pending(&console) == LATA_CONSOLE_RING - 1u,
          "the ring holds one slot less than its size");
    /* The two leading bytes are part of the history: accepted counts every
     * byte the ring took since init. */
    CHECK(console.written == 2u + LATA_CONSOLE_RING + 8u - 9u,
          "the written count excludes the drops");
}

int main(void)
{
    check_aic();
    check_wdt();
    check_console();

    printf("lata_apple: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
