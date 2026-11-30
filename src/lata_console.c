/* LATA console ring. See loongemu/lata_console.h. */
#include <string.h>

#include "loongemu/lata_console.h"

void lata_console_init(LataConsole *console)
{
    if (console == NULL) {
        return;
    }
    memset(console, 0, sizeof(*console));
}

static uint32_t ring_next(uint32_t slot)
{
    return (slot + 1u) % LATA_CONSOLE_RING;
}

void lata_console_write_byte(LataConsole *console, uint8_t byte)
{
    uint32_t next;

    if (console == NULL) {
        return;
    }
    next = ring_next(console->head);
    if (next == console->tail) {
        /* Full: drop rather than stall the guest. */
        console->dropped++;
        return;
    }
    console->ring[console->head] = byte;
    console->head = next;
    console->written++;
}

void lata_console_write_u32(LataConsole *console, uint32_t value)
{
    lata_console_write_byte(console, (uint8_t)(value & 0xffu));
}

int lata_console_read_byte(LataConsole *console, uint8_t *out)
{
    if (console == NULL || out == NULL || console->tail == console->head) {
        return 0;
    }
    *out = console->ring[console->tail];
    console->tail = ring_next(console->tail);
    return 1;
}

uint32_t lata_console_pending(const LataConsole *console)
{
    if (console == NULL) {
        return 0;
    }
    return (console->head + LATA_CONSOLE_RING - console->tail) %
           LATA_CONSOLE_RING;
}
