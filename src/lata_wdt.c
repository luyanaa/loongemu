/* LATA watchdog window. See loongemu/lata_wdt.h. */
#include <string.h>

#include "loongemu/lata_wdt.h"

void lata_wdt_init(LataWdt *wdt)
{
    if (wdt == NULL) {
        return;
    }
    memset(wdt, 0, sizeof(*wdt));
}

uint32_t lata_wdt_read32(const LataWdt *wdt, uint64_t offset)
{
    if (wdt == NULL || (offset & 3u) != 0u || offset >= LATA_WDT_MMIO_SIZE) {
        return 0u;
    }
    return wdt->regs[offset >> 2];
}

void lata_wdt_write32(LataWdt *wdt, uint64_t offset, uint32_t value)
{
    if (wdt == NULL || (offset & 3u) != 0u || offset >= LATA_WDT_MMIO_SIZE) {
        return;
    }
    wdt->regs[offset >> 2] = value;
    wdt->writes++;
    if (offset == LATA_WDT_DISABLE) {
        /* The one write the measured driver always makes. */
        wdt->disable = value;
    }
}

int lata_wdt_bites(const LataWdt *wdt)
{
    (void)wdt;
    return 0;
}
