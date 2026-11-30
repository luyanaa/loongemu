/* The vmapple-shaped device tree. See loongemu/lata-vmapple.h. */
#include <string.h>

#include "loongemu/lata-vmapple.h"

/* The FDT writer lives on the target side; the explicit path keeps -I dirs
 * from shadowing it, the same way src/lata_mmu.c takes the translator's
 * headers. */
#include "../target/arm/lata/include/lata-fdt.h"

#define VMAPPLE_MAX_CPU 8u

/* "#address-cells = 2" register pairs, big-endian cells. */
static void prop_reg(LataFdt *fdt, uint64_t base, uint64_t size)
{
    uint32_t cells[4] = {
        (uint32_t)(base >> 32), (uint32_t)base,
        (uint32_t)(size >> 32), (uint32_t)size
    };

    lata_fdt_prop_cells(fdt, "reg", cells, 4);
}


/* "prefix@hex" with the base address in lower-case hex, no leading zeros. */
static void unit_name(char *out, size_t cap, const char *prefix, uint64_t base)
{
    char digits[17];
    uint32_t len = 0;
    size_t n = strlen(prefix);

    if (n + 18u > cap) {
        out[0] = '\0';
        return;
    }
    memcpy(out, prefix, n);
    out[n++] = '@';
    do {
        uint32_t nibble = (uint32_t)(base & 0xfu);

        digits[len++] = (char)(nibble < 10u ? '0' + nibble : 'a' + nibble - 10u);
        base >>= 4;
    } while (base != 0u && len < sizeof(digits));
    while (len > 0u) {
        out[n++] = digits[--len];
    }
    out[n] = '\0';
}

/* cpu@N: one "running", the rest "waiting" -- exactly the iBoot shape. */
static void add_cpu(LataFdt *fdt, const LataVmappleConfig *cfg, uint32_t cpu)
{
    char name[16];
    uint32_t n = 0;

    name[n++] = 'c';
    name[n++] = 'p';
    name[n++] = 'u';
    name[n++] = '@';
    if (cpu >= 10u) {
        name[n++] = (char)('0' + (cpu / 10u));
    }
    name[n++] = (char)('0' + (cpu % 10u));
    name[n] = '\0';

    lata_fdt_begin_node(fdt, name);
    lata_fdt_prop_str(fdt, "device_type", "cpu");
    lata_fdt_prop_str(fdt, "compatible", "apple,arm-processor");
    lata_fdt_prop_u32(fdt, "reg", cpu);
    lata_fdt_prop_str(fdt, "state",
                      cpu == cfg->boot_cpu ? "running" : "waiting");
    lata_fdt_prop_u32(fdt, "timebase-frequency", cfg->timebase_hz);
    /* One cluster: without a performance-controller model the kernel must
     * not try to drive the P cluster, so every CPU reports E. */
    lata_fdt_prop_str(fdt, "cluster-type", "E");
    lata_fdt_end_node(fdt);
}

bool lata_vmapple_build_dt(const LataVmappleConfig *cfg, uint8_t *buf,
                           uint32_t cap, uint32_t *size)
{
    LataFdt fdt;

    if (cfg == NULL || buf == NULL || size == NULL) {
        return false;
    }
    /* The three shapes that are a guest-side panic are refused here. */
    if (cfg->ncpu == 0u || cfg->ncpu > VMAPPLE_MAX_CPU ||
        cfg->boot_cpu >= cfg->ncpu || cfg->timebase_hz == 0u ||
        cfg->dram_base == 0u || cfg->dram_size == 0u) {
        return false;
    }

    lata_fdt_begin(&fdt, buf, cap);
    fdt.boot_cpu = cfg->boot_cpu;

    lata_fdt_begin_node(&fdt, "");
    lata_fdt_prop_u32(&fdt, "#address-cells", 2);
    lata_fdt_prop_u32(&fdt, "#size-cells", 2);
    lata_fdt_prop_str(&fdt, "compatible",
                      cfg->compatible != NULL ? cfg->compatible
                                              : "loongemu,vmapple");
    lata_fdt_prop_str(&fdt, "model",
                      cfg->model != NULL ? cfg->model
                                         : "LoongEMU LATA vmapple machine");
    /* The counter frequency the timebase and the event stream derive from;
     * zero here is the event-stream panic, so it is a refused config. */
    lata_fdt_prop_u32(&fdt, "clock-frequency", cfg->timebase_hz);

    /* /chosen: arm_init panics without both of these. */
    lata_fdt_begin_node(&fdt, "chosen");
    lata_fdt_prop_u64(&fdt, "dram-base", cfg->dram_base);
    lata_fdt_prop_u64(&fdt, "dram-size", cfg->dram_size);
    lata_fdt_end_node(&fdt);

    lata_fdt_begin_node(&fdt, "cpus");
    lata_fdt_prop_u32(&fdt, "#address-cells", 1);
    lata_fdt_prop_u32(&fdt, "#size-cells", 0);
    for (uint32_t cpu = 0; cpu < cfg->ncpu; cpu++) {
        add_cpu(&fdt, cfg, cpu);
    }
    lata_fdt_end_node(&fdt);

    {
        /* /memory@<base>: the DRAM the kernel may manage. */
        char name[48];

        unit_name(name, sizeof(name), "memory", cfg->dram_base);
        lata_fdt_begin_node(&fdt, name);
        lata_fdt_prop_str(&fdt, "device_type", "memory");
        prop_reg(&fdt, cfg->dram_base, cfg->dram_size);
        lata_fdt_end_node(&fdt);
    }

    /* /arm-io: the bus the kernel's platform drivers bind to. */
    lata_fdt_begin_node(&fdt, "arm-io");
    lata_fdt_prop_str(&fdt, "compatible", "apple,arm-io");
    lata_fdt_prop_u32(&fdt, "#address-cells", 2);
    lata_fdt_prop_u32(&fdt, "#size-cells", 2);

    /* The interrupt controller.  The kernel's IRQ path binds to Apple's AIC,
     * not to a GIC, so the node it looks for is this one. */
    {
        char name[48];

        unit_name(name, sizeof(name), "aic", cfg->aic_base);
        lata_fdt_begin_node(&fdt, name);
    }
    lata_fdt_prop_str(&fdt, "compatible", "apple,aic");
    prop_reg(&fdt, cfg->aic_base, cfg->aic_size);
    lata_fdt_prop_u32(&fdt, "#interrupt-cells", 1);
    lata_fdt_prop_empty(&fdt, "interrupt-controller");
    lata_fdt_prop_u32(&fdt, "phandle", LATA_VMAPPLE_AIC_PHANDLE);
    lata_fdt_end_node(&fdt);

    /* The console.  The kernel ml_io_maps every reg entry of this node, so
     * the window must be a modelled device: without it the first read of
     * the UART registers is a data abort.  The dockchannel register layout is
     * not measured in our sources, so a board with no model for it leaves
     * uart_base at 0 and this node out -- a tree that claims an unmodelled
     * window is worse than one that names no console. */
    if (cfg->uart_base != 0u) {
        char name[48];

        unit_name(name, sizeof(name), "dockchannel-uart", cfg->uart_base);
        lata_fdt_begin_node(&fdt, name);
        lata_fdt_prop_str(&fdt, "compatible", "apple,dockchannel-uart");
        prop_reg(&fdt, cfg->uart_base, cfg->uart_size);
        lata_fdt_prop_u32(&fdt, "interrupt-parent",
                          LATA_VMAPPLE_AIC_PHANDLE);
        lata_fdt_prop_u32(&fdt, "interrupts", cfg->uart_irq);
        lata_fdt_end_node(&fdt);
    }

    /* The watchdog: AppleARMWatchdogTimer::start writes WD0 even when the
     * command line disables it, so the window has to answer. */
    if (cfg->wdt_base != 0u) {
        char name[48];

        unit_name(name, sizeof(name), "wdt", cfg->wdt_base);
        lata_fdt_begin_node(&fdt, name);
        lata_fdt_prop_str(&fdt, "compatible", "apple,wdt");
        prop_reg(&fdt, cfg->wdt_base, cfg->wdt_size);
        lata_fdt_end_node(&fdt);
    }

    lata_fdt_end_node(&fdt); /* arm-io */
    lata_fdt_end_node(&fdt); /* root */

    return lata_fdt_finish(&fdt, size);
}
