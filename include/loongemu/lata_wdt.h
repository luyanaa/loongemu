/*
 * LATA watchdog: the window an Apple watchdog driver pokes.
 *
 * Only three facts about this device are measured (Snapintosh,
 * compat/watchdog.c): the window is 0x1000 bytes, drivers touch 0x10, 0x14
 * and 0x1c, and a write to 0x1c disables the timer --
 * AppleARMWatchdogTimer::start performs that write even when the kernel was
 * told `wdt=-1`, so a board that does not answer it hangs the driver.
 *
 * Everything past that is deliberately an echo register file: a guest that
 * probes an offset gets back what it last wrote instead of a data abort, and
 * the model never bites.  A real board must not reset because the emulator's
 * clocks are not the guest's: a bite here would be a model artefact, not a
 * guest bug.  Should a driver ever need a bite, the board raises its own
 * reset request; this struct reports only what was written.
 */
#ifndef LOONGEMU_LATA_WDT_H
#define LOONGEMU_LATA_WDT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LATA_WDT_MMIO_SIZE 0x1000u
#define LATA_WDT_REGS (LATA_WDT_MMIO_SIZE / 4u)

/* The measured offsets. */
#define LATA_WDT_REG_10 0x10u
#define LATA_WDT_REG_14 0x14u
#define LATA_WDT_DISABLE 0x1cu

typedef struct LataWdt {
    uint32_t regs[LATA_WDT_REGS];  /* echo of the last write per word */
    uint32_t disable;              /* the last value written to 0x1c */
    uint32_t writes;
} LataWdt;

void lata_wdt_init(LataWdt *wdt);
uint32_t lata_wdt_read32(const LataWdt *wdt, uint64_t offset);
void lata_wdt_write32(LataWdt *wdt, uint64_t offset, uint32_t value);
/* Always 0: the model never bites.  Present so a board can bind the
 * question rather than assume it. */
int lata_wdt_bites(const LataWdt *wdt);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_WDT_H */
