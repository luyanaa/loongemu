/*
 * LATA console: the byte sink a guest's console writes into.
 *
 * Both console paths a LATA guest can take end here: the PL011 the SBSA
 * kernel drives and the window an Apple kernel writes to.  The board reads
 * the ring from the host side (the bare harness prints it, a hosted test
 * asserts on it), which keeps the two UART models from each inventing an
 * output hook.
 *
 * The ring drops bytes when the host does not drain it and counts them: a
 * boot that outputs more than the ring holds must not stall the guest, and a
 * silent loss would be worse than a counted one.
 */
#ifndef LOONGEMU_LATA_CONSOLE_H
#define LOONGEMU_LATA_CONSOLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LATA_CONSOLE_RING 4096u

typedef struct LataConsole {
    uint8_t ring[LATA_CONSOLE_RING];
    uint32_t head;      /* next write slot */
    uint32_t tail;      /* next read slot */
    uint64_t written;   /* bytes accepted */
    uint64_t dropped;   /* bytes lost to a full ring */
} LataConsole;

void lata_console_init(LataConsole *console);
void lata_console_write_byte(LataConsole *console, uint8_t byte);
/* A UART data register write: the low byte is the character. */
void lata_console_write_u32(LataConsole *console, uint32_t value);
/* Pop one byte; 1 when one was available. */
int lata_console_read_byte(LataConsole *console, uint8_t *out);
uint32_t lata_console_pending(const LataConsole *console);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_CONSOLE_H */
