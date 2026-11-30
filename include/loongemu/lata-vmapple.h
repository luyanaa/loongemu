/*
 * The vmapple-shaped device tree: the minimum an Apple arm64 kernel looks for
 * before it can reach its own console, built from the requirements measured
 * on real hardware (Snapintosh, docs/BOOT-CHAIN.md and probes/appledt.py:
 * every node below names the panic that a missing or misshapen node causes).
 *
 * This is deliberately NOT Apple's own stock tree and not a copy of one: the
 * machine builds its own, which is what makes it possible to leave out every
 * device this board does not model instead of faking it.  What must be right
 * is the shape the kernel reads:
 *
 *   /clock-frequency        0 here is a panic (event-stream bit index -2)
 *   /chosen/dram-base       absent is a panic (arm_init_sptm.c:1120)
 *   /chosen/dram-size       absent is a panic, same site
 *   /cpus/cpuN/state        exactly one "running"; none is a NULL boot_cpu
 *                           dereference, because the assert is release-
 *                           stripped
 *   /cpus/cpuN/timebase     the boot CPU's counter frequency
 *   /memory                 the DRAM the kernel may manage
 *   /arm-io/dockchannel-uart  the console node; the kernel ml_io_maps every
 *                           reg entry and reads the second window
 *   /arm-io/aic             the interrupt controller the kernel's IRQ path
 *                           binds to (a GIC is not what it asks for)
 *   /arm-io/wdt             AppleARMWatchdogTimer::start writes WD0 even
 *                           with wdt=-1 on the command line
 *
 * Apple's tree is the ADT format, not FDT; a board that boots a stock Apple
 * DT must convert it (Snapintosh writes ADT directly).  LATA generates its
 * own, so it writes FDT -- the same tree the SBSA path uses, from the same
 * writer (target/arm/lata/lata-fdt.c).
 */
#ifndef LOONGEMU_LATA_VMAPPLE_H
#define LOONGEMU_LATA_VMAPPLE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The AIC phandle the interrupt-parent properties point at. */
#define LATA_VMAPPLE_AIC_PHANDLE 1u

typedef struct LataVmappleConfig {
    const char *compatible;   /* the machine's own string */
    const char *model;
    uint64_t dram_base;       /* /chosen dram-base and /memory reg */
    uint64_t dram_size;
    uint32_t ncpu;
    uint32_t boot_cpu;        /* the one cpu whose state is "running" */
    uint32_t timebase_hz;     /* /clock-frequency and the cpu timebase */
    uint64_t uart_base;       /* the console window (dockchannel-uart) */
    uint32_t uart_size;
    uint32_t uart_irq;        /* an AIC line number */
    uint64_t aic_base;
    uint32_t aic_size;
    uint64_t wdt_base;        /* 0 leaves the watchdog node out */
    uint32_t wdt_size;
} LataVmappleConfig;

/*
 * Build the tree into `buf` (capacity `cap`), reporting its size in `size`.
 * Returns false when the buffer is too small or the configuration cannot be
 * expressed (no CPU, boot_cpu out of range, a zero timebase -- the three
 * shapes that are a panic on the guest side, refused here instead).
 */
bool lata_vmapple_build_dt(const LataVmappleConfig *cfg, uint8_t *buf,
                           uint32_t cap, uint32_t *size);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_VMAPPLE_H */
