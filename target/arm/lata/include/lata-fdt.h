#ifndef LATA_FDT_H
#define LATA_FDT_H

#include <stdint.h>
#include <stdbool.h>

#include "loongemu/lata-machine.h"

/*
 * LATA SBSA device-tree writer.
 *
 * The boot contract hands the guest a flattened device tree describing the
 * board: one cpu node per online CPU (enable-method "spin-table" with a
 * cpu-release-addr per secondary), the GIC (its two MMIO frames and the
 * maintained PPIs), the generic timer, the PL011 UART and the memory bank.
 * The writer is a self-contained block builder, modelled on the LATR one:
 * FDT_MAGIC / BEGIN_NODE / PROP / END_NODE / END over a big-endian struct
 * block plus a strings block, sized to fit and never written past capacity.
 */

#define LATA_FDT_MAGIC 0xd00dfeedu
#define LATA_FDT_BEGIN_NODE 1u
#define LATA_FDT_END_NODE 2u
#define LATA_FDT_PROP 3u
#define LATA_FDT_NOP 4u
#define LATA_FDT_END 9u
#define LATA_FDT_VERSION 17u
#define LATA_FDT_LAST_COMP_VERSION 16u

/* The machine's address map, as the DTB describes it. */
#define LATA_FDT_GICD_BASE LATA_MACHINE_GICD_BASE
#define LATA_FDT_GICC_BASE LATA_MACHINE_GICC_BASE
#define LATA_FDT_GICD_SIZE LATA_GICD_MMIO_SIZE
#define LATA_FDT_GICC_SIZE LATA_GICC_MMIO_SIZE
#define LATA_FDT_UART_BASE LATA_MACHINE_UART_BASE
#define LATA_FDT_UART_SIZE 0x1000u
#define LATA_FDT_TIMER_IRQ 30u /* the EL1 physical timer PPI, banked */

typedef struct LataFdt {
    uint8_t *buf;
    uint32_t cap;
    uint32_t struct_off;
    uint32_t struct_len;
    uint32_t strings_off;
    uint32_t strings_len;
    uint32_t boot_cpu;      /* the boot CPU's phandle */
    uint32_t release_addr;  /* holding-pen release word per secondary */
    bool failed;
    /* /memreserve/ entries: guest must not place the kernel over these. */
    struct {
        uint64_t addr;
        uint64_t size;
    } memreserve[4];
    uint32_t memreserve_count;
} LataFdt;

#define LATA_FDT_MAX_MEMRESERVE 4

void lata_fdt_begin(LataFdt *fdt, uint8_t *buf, uint32_t cap);
int lata_fdt_add_memreserve(LataFdt *fdt, uint64_t addr, uint64_t size);
bool lata_fdt_finish(LataFdt *fdt, uint32_t *size);

void lata_fdt_begin_node(LataFdt *fdt, const char *name);
void lata_fdt_end_node(LataFdt *fdt);
void lata_fdt_prop_u32(LataFdt *fdt, const char *name, uint32_t value);
void lata_fdt_prop_u64(LataFdt *fdt, const char *name, uint64_t value);
void lata_fdt_prop_str(LataFdt *fdt, const char *name, const char *value);
/* A present-but-zero-length property: `ranges` (identity mapping) and
 * boolean flags like `no-map`. */
void lata_fdt_prop_empty(LataFdt *fdt, const char *name);
void lata_fdt_prop_cells(LataFdt *fdt, const char *name,
                         const uint32_t *cells, uint32_t count);
#endif
