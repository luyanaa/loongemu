/* Host tests for the LATA GIC and generic timer models. */
#include <stdio.h>
#include <string.h>

#include "loongemu/lata_gic.h"
#include "loongemu/lata_timer.h"

static int checks;
static int failures;

#define CHECK(cond, name)                                                   \
    do {                                                                    \
        checks++;                                                           \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "LATA-GIC: FAIL %s\n", name);                   \
        }                                                                   \
    } while (0)

/* The EL1 physical timer PPI, the id a board wires the timer to. */
#define EL1_PHYS_TIMER_PPI 30u
#define UART_SPI 40u

static uint32_t isenabler_off(uint32_t irq)
{
    return 0x100u + 4u * (irq / 32u);
}

static uint32_t icpendr_off(uint32_t irq)
{
    return 0x280u + 4u * (irq / 32u);
}

static void drop_line(LataGic *gic, uint32_t irq)
{
    lata_gic_set_line(gic, 0, irq, 0);
    lata_gic_distributor_write32(gic, 0, icpendr_off(irq), 1u << (irq % 32u));
}

int main(void)
{
    LataGic gic;
    LataTimer timer;
    LataGicAck ack;

    CHECK(lata_gic_init(&gic, 96, 1) == 1, "init accepts 96 lines");
    CHECK(lata_gic_init(&gic, 0, 1) == 0, "init rejects zero lines");
    CHECK(lata_gic_init(&gic, LATA_GIC_MAX_IRQ + 1, 1) == 0,
          "init rejects too many lines");
    CHECK(lata_gic_init(&gic, 96, 1) == 1, "re-init succeeds");

    /* The controller starts quiet: no line, no request, idle priority. */
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "no pending at reset");
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == LATA_GIC_SPURIOUS, "idle ack is spurious");

    /* Distributor register decode. */
    lata_gic_distributor_write32(&gic, 0, 0x000, 1u);
    CHECK(lata_gic_distributor_read32(&gic, 0, 0x000) == 1u, "CTLR round-trips");
    CHECK(lata_gic_distributor_read32(&gic, 0, 0x004) == (96u + 31u) / 32u - 1u,
          "TYPER reports the ITLinesNumber");
    CHECK(lata_gic_distributor_read32(&gic, 0, 0x008) == 0x4c415441u,
          "IIDR reports the implementer id");

    /* Per-line enable gates signalling, not latching. */
    lata_gic_set_line(&gic, 0, EL1_PHYS_TIMER_PPI, 1);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "a disabled line stays quiet");
    CHECK(lata_gic_distributor_read32(&gic, 0, 0x200u + 4u * (EL1_PHYS_TIMER_PPI / 32u)) != 0,
          "ISPENDR still shows the latched request");
    lata_gic_distributor_write32(&gic, 0, isenabler_off(EL1_PHYS_TIMER_PPI),
                                 1u << (EL1_PHYS_TIMER_PPI % 32u));
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "enabling the line signals it");

    /* Level rule: ack clears the latch; a line still high at completion
     * re-latches; ICPENDR is how software drops a stale request. */
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == EL1_PHYS_TIMER_PPI, "ack returns the best pending id");
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "ack clears the latch");
    lata_gic_complete(&gic, 0, EL1_PHYS_TIMER_PPI);
    CHECK(lata_gic_has_pending(&gic, 0) == 1,
          "a line still high at completion re-latches");
    drop_line(&gic, EL1_PHYS_TIMER_PPI);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "ICPENDR drops the stale latch");

    /* A pulse latches even while the line is gone. */
    lata_gic_set_line(&gic, 0, UART_SPI, 1);
    lata_gic_set_line(&gic, 0, UART_SPI, 0);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "an unenabled pulse stays quiet");
    lata_gic_distributor_write32(&gic, 0, isenabler_off(UART_SPI),
                                 1u << (UART_SPI % 32u));
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "the pulse signals once enabled");
    drop_line(&gic, UART_SPI);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "cleanup");

    /* Priority arbitration: the lowest priority value wins. */
    lata_gic_set_line(&gic, 0, 4, 1);
    lata_gic_set_line(&gic, 0, 9, 1);
    lata_gic_distributor_write32(&gic, 0, isenabler_off(4), 1u << 4);
    lata_gic_distributor_write32(&gic, 0, isenabler_off(9), 1u << 9);
    /* IPRIORITYR is one byte per interrupt: offset 0x400 + irq. */
    lata_gic_distributor_write32(&gic, 0, 0x400u + 4u, 2u);   /* irq 4 */
    lata_gic_distributor_write32(&gic, 0, 0x400u + 9u, 5u);   /* irq 9 */
    CHECK(lata_gic_distributor_read32(&gic, 0, 0x400u + 4u) == 0x00000002u,
          "priority register round-trips");
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == 4, "the lower priority value is claimed first");
    CHECK(gic.cpu[0].running_prio == 2, "the running priority follows the claim");
    CHECK(lata_gic_cpu_read32(&gic, 0, LATA_GICC_RPR) == 2, "RPR reports it");
    drop_line(&gic, 4); /* the handler serviced the cause: the line drops */
    lata_gic_complete(&gic, 0, 4);
    CHECK(lata_gic_cpu_read32(&gic, 0, LATA_GICC_RPR) == 0xffu,
          "completion restores the idle priority");
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == 9, "the next request follows after completion");
    drop_line(&gic, 9);
    lata_gic_complete(&gic, 0, 9);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "arbitration scenario cleaned up");

    /* Timer wiring: init, CTL gating, compare, TVAL/CVAL views. */
    CHECK(lata_timer_init(&timer, &gic, 0, EL1_PHYS_TIMER_PPI, 62500000) == 1,
          "timer init binds the line");
    CHECK(lata_timer_init(&timer, NULL, 0, 0, 62500000) == 0,
          "timer init rejects a missing GIC");
    CHECK(lata_timer_read_cntfrq(&timer) == 62500000, "CNTFRQ round-trips");
    CHECK(lata_timer_read_cntpct(&timer) == 0, "counter starts at zero");
    CHECK(lata_timer_read_ctl(&timer) == LATA_TIMER_CTL_IMASK,
          "timer starts disabled and masked");

    lata_timer_write_tval(&timer, 100);
    CHECK(lata_timer_read_cval(&timer) == 100, "TVAL write derives CVAL");
    CHECK((lata_timer_read_ctl(&timer) & LATA_TIMER_CTL_ISTATUS) == 0,
          "a disabled timer never sets ISTATUS");
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "and never asserts its line");

    lata_timer_write_ctl(&timer, LATA_TIMER_CTL_ENABLE);
    CHECK((lata_timer_read_ctl(&timer) & LATA_TIMER_CTL_ISTATUS) == 0,
          "enabled but the condition is not met yet");
    lata_timer_advance(&timer, 99);
    CHECK(lata_timer_read_cntpct(&timer) == 99, "counter advances");
    CHECK((lata_timer_read_ctl(&timer) & LATA_TIMER_CTL_ISTATUS) == 0,
          "one tick short of the compare");
    lata_timer_advance(&timer, 1);
    CHECK((lata_timer_read_ctl(&timer) & LATA_TIMER_CTL_ISTATUS) != 0,
          "ISTATUS sets when the condition is met");
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "the timer asserts its PPI");
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == EL1_PHYS_TIMER_PPI, "the PPI reaches the CPU interface");

    /* The timer keeps its line high while the condition holds, so an
     * unmasked completion re-latches -- the handler must mask or re-arm. */
    lata_gic_complete(&gic, 0, EL1_PHYS_TIMER_PPI);
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "unmasked re-fire after completion");
    drop_line(&gic, EL1_PHYS_TIMER_PPI);

    /* Masking drops the line but never the readable condition: ISTATUS
     * follows the timer condition, IMASK only gates the output. */
    lata_timer_write_ctl(&timer,
                         LATA_TIMER_CTL_ENABLE | LATA_TIMER_CTL_IMASK);
    CHECK((lata_timer_read_ctl(&timer) & LATA_TIMER_CTL_ISTATUS) != 0,
          "ISTATUS survives IMASK");
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "the line dropped with the mask");

    /* Re-arm through TVAL.  Re-enabling with the old compare still met
     * asserts the line immediately; software drops that stale latch. */
    lata_timer_write_ctl(&timer, LATA_TIMER_CTL_ENABLE);
    lata_timer_write_tval(&timer, 50);
    drop_line(&gic, EL1_PHYS_TIMER_PPI);
    lata_timer_advance(&timer, 49);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "not yet at the new compare");
    CHECK(lata_timer_read_tval(&timer) == 1, "TVAL counts down");
    lata_timer_advance(&timer, 1);
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "the re-armed timer fires");
    CHECK(lata_timer_read_tval(&timer) == 0,
          "TVAL clamps at 0 once the condition is met");
    drop_line(&gic, EL1_PHYS_TIMER_PPI);

    /* TVAL is the low 32 bits of CVAL - CNTPCT: a far-future compare reads
     * as the truncated difference, and a fired timer wraps negative. */
    lata_timer_write_cval(&timer, UINT64_C(1) << 40);
    CHECK(lata_timer_read_tval(&timer) ==
              (uint32_t)((UINT64_C(1) << 40) - timer.now_ticks),
          "TVAL reads the truncated compare difference");

    /* GICC decode: CTLR and EOIR/complete. */
    CHECK(lata_gic_cpu_read32(&gic, 0, 0x000) == 0u, "GICC CTLR starts clear");
    lata_gic_cpu_write32(&gic, 0, 0x000, 1u);
    CHECK(lata_gic_cpu_read32(&gic, 0, 0x000) == 1u, "GICC CTLR round-trips");
    lata_gic_set_line(&gic, 0, UART_SPI, 1);
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == UART_SPI, "EOIR prep: the uart claim");
    lata_gic_cpu_write32(&gic, 0, LATA_GICC_EOIR, UART_SPI); /* EOIR = complete */
    CHECK(gic.cpu[0].running_prio == 0xffu, "EOIR completes the interrupt");
    drop_line(&gic, UART_SPI);
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "final cleanup");

    /* 3.2: ITARGETSR routes a SPI only to the CPUs its mask names. */
    lata_gic_distributor_write32(&gic, 0, 0x800u + UART_SPI, 0x01u);
    lata_gic_set_line(&gic, 0, UART_SPI, 1);
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "cpu 0 sees its own target");
    CHECK(lata_gic_has_pending(&gic, 1) == 0, "cpu 1 does not");
    CHECK(lata_gic_distributor_read32(&gic, 0, 0x800u + UART_SPI) == 0x01u,
          "ITARGETSR reads back the mask");
    drop_line(&gic, UART_SPI);

    /* 3.2: GICC_PMR gates signalling by priority; BPR selects the group. */
    gic.cpu[0].pmr = 4u;
    gic.cpu[0].bpr = 0u;
    lata_gic_set_line(&gic, 0, 4, 1);
    lata_gic_distributor_write32(&gic, 0, isenabler_off(4), 1u << 4);
    lata_gic_distributor_write32(&gic, 0, 0x400u + 4u, 4u); /* prio 4 == pmr */
    CHECK(lata_gic_has_pending(&gic, 0) == 0,
          "a priority equal to PMR does not signal (>= PMR is masked)");
    lata_gic_distributor_write32(&gic, 0, 0x400u + 4u, 3u); /* prio 3 < pmr */
    CHECK(lata_gic_has_pending(&gic, 0) == 1, "a higher priority signals");
    lata_gic_distributor_write32(&gic, 0, 0x400u + 4u, 6u); /* prio 6 > pmr */
    CHECK(lata_gic_has_pending(&gic, 0) == 0, "masked again");
    ack = lata_gic_acknowledge(&gic, 0);
    CHECK(ack.irq == LATA_GIC_SPURIOUS,
          "PMR-gated requests are not acknowledged either");
    gic.cpu[0].bpr = 1u; /* group = prio >> 2: a prio-4 irq sits at group 1 */
    lata_gic_distributor_write32(&gic, 0, 0x400u + 4u, 4u);
    gic.cpu[0].running_prio = 5u; /* running group = 5 >> 2 = 1 */
    CHECK(lata_gic_has_pending(&gic, 0) == 0,
          "the same group as the running interrupt does not pre-empt");
    gic.cpu[0].running_prio = 0xffu; /* idle again */
    drop_line(&gic, 4);
    gic.cpu[0].pmr = 0xffu;

    printf("checks %d failures %d\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
