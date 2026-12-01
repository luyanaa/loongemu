/*
 * LATA SBSA machine: the AArch64 analogue of LATR's machine loop.
 *
 * The machine owns per-CPU translator contexts and TB caches, the GIC and the
 * generic timer, the exit device and the vclock; the dispatcher runs the CPUs
 * either cooperatively in one host thread (`lata_machine_run`) or one hart per
 * pthread (`lata_machine_run_hart`). The sync and chain primitives are the
 * LATR ones (plain C11 atomics, so they compile hosted and freestanding);
 * `LataSystem` is the board: GIC + timer + PL011 + exit device, with a spin
 * lock around each device access per the device-serialisation rule.
 */
#ifndef LOONGEMU_LATA_MACHINE_H
#define LOONGEMU_LATA_MACHINE_H

#include <stdint.h>
#include <stdbool.h>

/* The AArch64 CPU state shim (lata/compat/target/arm/cpu.h): host-compilable
 * and shared with the translator build. */
#include "target/arm/cpu.h"

#include "loongemu/lata_gic.h"
#include "loongemu/lata_timer.h"
#include "loongemu/lata_dispatch.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LATA_MACHINE_MAX_CPU LATA_GIC_MAX_CPU
/* Fence completion bound (spin count, not a wall clock). */
#ifndef LATA_SMP_ACK_SPINS
#define LATA_SMP_ACK_SPINS UINT64_C(100000000)
#endif
/* SBSA board layout: firmware at RAM base, kernel at +2 MiB, DTB reserve.
 * RAM base is 0x80000000 because that is where the LoongArch QEMU virt board
 * puts real DRAM (highram alias 0x80000000-0xafffffff): 0x40000000, the MIPS
 * loongson3-virt highmem base this project used before, is the PCIe MMIO
 * aperture on the loongarch virt machine — writes there vanish and reads
 * return 0xff. */
#define LATA_MACHINE_RAM_BASE UINT64_C(0x80000000)
#define LATA_MACHINE_FIRMWARE_BASE LATA_MACHINE_RAM_BASE
#define LATA_MACHINE_KERNEL_BASE (LATA_MACHINE_RAM_BASE + UINT64_C(0x00200000))
#define LATA_MACHINE_FIRMWARE_MAX UINT64_C(0x00200000)
/* The initial ramdisk: loaded here and published through /chosen
 * (linux,initrd-start/end), the arm64 Image boot protocol. 64 MiB in: the
 * real Alpine Image spans 0x80200000..0x822d0000 (34.4 MB), so 32 MiB would
 * collide with it. */
#define LATA_MACHINE_INITRD_BASE (LATA_MACHINE_RAM_BASE + UINT64_C(0x04000000))
#define LATA_MACHINE_DTB_SIZE (64u << 10)
#define LATA_MACHINE_DTB_RESERVE UINT64_C(0x00100000)
#define LATA_MACHINE_UART_BASE UINT64_C(0x1c090000) /* SBSA PL011 */
#define LATA_MACHINE_EXIT_BASE UINT64_C(0x1c0a0000)
#define LATA_MACHINE_EXIT_SIZE UINT64_C(0x1000)
#define LATA_MACHINE_TIMEBASE 10000000u
/* GIC frames and the per-CPU timer register window. */
#define LATA_MACHINE_GICD_BASE UINT64_C(0x1c000000)
#define LATA_MACHINE_GICC_BASE UINT64_C(0x1c001000)
/* CNTP_CTL/CVAL of CPU i live at CNTP_CTL0 + 0x100*i: CTL +0x00, TVAL +0x08,
 * CVAL +0x10. (The real architecture banks these in system registers; the
 * machine models the bank as an MMIO window the VMM routes, the same shape
 * the bare-metal image's helper uses.) */
#define LATA_MACHINE_CNTP_CTL0 UINT64_C(0x1c0b0000)
/* Spin-table release words: one 8-byte-aligned word per CPU in low RAM. A
 * secondary spins on its word until it reads the entry address. The word is
 * a 64-bit LITTLE-ENDIAN value (the Linux spin-table contract); the DTB
 * cpu-release-addr property is big-endian, which is a different thing. */
#define LATA_MACHINE_RELEASE_BASE (LATA_MACHINE_RAM_BASE + UINT64_C(0x300))
/* The holding-pen code the machine writes for each secondary: it polls its
 * release word, WFEs while it is zero, and branches to the entry it reads.
 * One 64-byte slot per CPU, same reserved page as the release words. */
#define LATA_MACHINE_HOLDING_PEN_BASE (LATA_MACHINE_RAM_BASE + UINT64_C(0x400))
#define LATA_MACHINE_HOLDING_PEN_STRIDE UINT64_C(0x40)
/* The reserved low-RAM page holding the release words and the pen (the guest
 * must not place the kernel or initrd over it). */
#define LATA_MACHINE_SPIN_RESERVE (LATA_MACHINE_RAM_BASE + UINT64_C(0x000))
#define LATA_MACHINE_SPIN_RESERVE_SIZE UINT64_C(0x1000)

/* ---- LATR-shaped per-hart primitives (plain C11 atomics) -------------- */

typedef enum LataHartCommand {
    LATA_HART_PARKED = 0, /* idle until an event arrives */
    LATA_HART_RUN = 1,    /* dispatch guest code */
    LATA_HART_STOP = 2    /* leave the scheduler thread */
} LataHartCommand;

typedef bool (*LataHartWaitFn)(void *opaque, uint32_t *wake_seen,
                               uint32_t spin_limit);

typedef struct LataHartSync {
    volatile uint32_t command;
    volatile uint32_t wake;
    volatile uint32_t exit_request;
    volatile uint64_t exit_count;
    LataHartWaitFn wait;
    void *wait_opaque;
} LataHartSync;

void lata_hart_sync_init(LataHartSync *sync);
void lata_hart_sync_set_waiter(LataHartSync *sync, LataHartWaitFn wait,
                               void *opaque);
void lata_hart_set_command(LataHartSync *sync, LataHartCommand command);
LataHartCommand lata_hart_command(const LataHartSync *sync);
void lata_hart_wake(LataHartSync *sync);
uint32_t lata_hart_wake_count(const LataHartSync *sync);
void lata_hart_request_exit(LataHartSync *sync);
bool lata_hart_take_exit(LataHartSync *sync);
uint32_t lata_hart_exit_pending(const LataHartSync *sync);
uint32_t lata_hart_exit_count(const LataHartSync *sync);
LataHartCommand lata_hart_park_wait(LataHartSync *sync, uint32_t spin_limit);
enum { LATA_HART_NEXT_DISPATCH = 0, LATA_HART_NEXT_YIELD, LATA_HART_NEXT_STOP };
int lata_hart_next_action(LataHartSync *sync);

/* ---- Chain control ---------------------------------------------------- */

typedef enum LataChainBreak {
    LATA_CHAIN_BREAK_INTERRUPT = 0, /* an interrupt became pending/delivered */
    LATA_CHAIN_BREAK_SFENCE = 1,    /* sfence_pending: cross-core broadcast */
    LATA_CHAIN_BREAK_FENCE_I = 2,   /* fence_i_pending: cross-core broadcast */
    LATA_CHAIN_BREAK_WFI = 3,       /* wfi_pending: C-side idle handling */
    LATA_CHAIN_BREAK_EXCEPTION = 4, /* guest trap latched: C-side diagnostics */
    LATA_CHAIN_BREAK_RECLAIM = 5,   /* arena reclaimed: code may move */
    LATA_CHAIN_BREAK_MISS = 6,      /* lookup miss: must translate */
    LATA_CHAIN_BREAK_BUDGET = 7,    /* chain length policy exhausted */
    LATA_CHAIN_BREAK_COUNT = 8
} LataChainBreak;

#define LATA_CHAIN_CAND_SLOTS 4

typedef struct LataChainCandidate {
    uint64_t pc;
    uint64_t key[2];
    uint64_t generation;
} LataChainCandidate;

typedef struct LataChainControl {
    uint64_t chain_epoch;
    uint64_t tb_generation;
    uint64_t links; /* P0 must keep this at 0 */
    uint64_t length_histogram[8];
    uint64_t breaks[LATA_CHAIN_BREAK_COUNT];
    uint32_t max_chain; /* policy cap, 0 = chaining disabled */
    LataChainCandidate candidates[LATA_CHAIN_CAND_SLOTS];
    uint64_t candidate_hits;
    uint64_t candidate_stores;
} LataChainControl;

void lata_chain_init(LataChainControl *chain, uint32_t max_chain);
void lata_chain_break(LataChainControl *chain, LataChainBreak reason);
void lata_chain_tb_changed(LataChainControl *chain);
void lata_chain_record_length(LataChainControl *chain, uint32_t length);
/* Phase A link probe: 1 when the candidate for (pc, key) is still valid,
 * still inside the arena's generation and key-matched; 0 otherwise (and P0
 * with max_chain == 0 never links). */
int lata_chain_link_candidate(LataChainControl *chain, uint64_t pc,
                              const uint64_t key[2]);
void lata_chain_remember(LataChainControl *chain, uint64_t pc,
                         const uint64_t key[2]);
uint64_t lata_chain_epoch(const LataChainControl *chain);
uint64_t lata_chain_tb_generation(const LataChainControl *chain);
uint64_t lata_chain_links(const LataChainControl *chain);
uint64_t lata_chain_breaks(const LataChainControl *chain,
                           LataChainBreak reason);
uint64_t lata_chain_total_breaks(const LataChainControl *chain);
const char *lata_chain_break_name(LataChainBreak reason);

/* ---- Board ------------------------------------------------------------ */

typedef struct LataSystem {
    LataGic gic;
    LataTimer timer;      /* EL1 physical timer of the boot CPU */
    struct {
        uint64_t base;
        uint32_t irq;
        bool attached;
    } uart;
    struct {
        uint64_t base;
        uint64_t size;
        bool attached;
    } exit_device;
    struct {
        uint64_t ram_base;
        uint64_t ram_size;
        uint8_t *ram;
    } mem;
    /* Guarded-state lock; failures are counted, never silently ignored. */
    volatile int device_lock;
    volatile uint64_t device_lock_acquisitions;
    volatile uint64_t device_lock_failures;
} LataSystem;

/* ---- Machine ---------------------------------------------------------- */

typedef struct LataMachineCpu {
    uint32_t hartid;      /* MPIDR-style aff0 for now */
    bool online;
    LataHartSync park;
    LataChainControl chain;
    CPUARMState env;      /* the CPU state the translator context runs in */
    uint64_t tbs;         /* blocks dispatched (diagnostics) */
    uint64_t last_code;   /* last emitted host word count */
    uint64_t wake_events;
    uint64_t irq_taken;   /* IRQ exceptions delivered at the block boundary */
    uint8_t wfi;          /* set by helper_lata_wfi, cleared by a wake */
    /* Per-CPU EL1 physical timer (PPI 30 is banked per CPU). */
    LataTimer timer;
    /* Per-CPU EL1 virtual timer (PPI 27). Linux prefers the virtual timer
     * for its clockevent when the DT advertises the virtual PPI, so this
     * bank must exist and share the same system counter. */
    LataTimer vtimer;
} LataMachineCpu;

typedef struct LataMachineCpu LataMachineCpu;
typedef struct LataDispatch LataDispatch;

typedef struct LataMachine {
    LataSystem sys;
    uint32_t ncpu;
    uint32_t boot_cpu;
    LataMachineCpu cpu[LATA_MACHINE_MAX_CPU];
    uint64_t firmware_entry;
    uint64_t kernel_entry;
    uint64_t dtb_addr;
    uint64_t dtb_size;
    uint64_t initrd_addr;
    uint64_t initrd_size;
    bool firmware_loaded;
    bool kernel_loaded;
    bool initrd_loaded;
    bool dtb_ready;
    bool booted;
    /* Set by lata_machine_mmu_ops_enable(): dispatch_once re-installs the
     * translating mem-ops on the (lazily created, rebindable) context. */
    bool mmu_ops_installed;
    /* PL011/SBSA UART console (uart@1c090000, reg-shift 2): a guest store to
     * DR emits one byte through the hook - NULL drops it, still counted. FR
     * reads as TXFE|RXFE so the driver never waits. This is the earlycon
     * pipe: the boot console's first bytes land here. */
    void (*uart_out)(void *opaque, uint8_t byte);
    void *uart_out_opaque;
    uint64_t uart_bytes;
    bool failed;
    bool trapped;
    uint64_t trap_count;
    uint64_t dispatch_count;
    uint64_t wake_events_total;
    uint64_t exit_request; /* set by the exit device, stops the machine */
    uint32_t ack_value;    /* last IAR read */
    /* Translation hooks; the bare-metal image installs the real ones. */
    void (*enter_tb)(void *env, void *code);
    void (*translate_tb)(void *env, uint64_t pc);
    void (*translated_tb)(void *env, uint64_t pc, uint32_t host_words,
                          uint32_t guest_insns);
    /* Multi-TB dispatcher: step one cached TB per dispatch_once. */
    LataDispatch *dispatch;
    /* Per-step rebind: points the translate context at the hart that is
     * about to run, so the ops' next_pc reads the right env. */
    void (*dispatch_bind)(void *opaque, CPUARMState *env);
    void *bind_opaque;
    void *enter_tb_opaque;
    /* Multi-TB dispatcher (loongemu/lata_dispatch.h), NULL until installed. */
    char bootargs[256];
} LataMachine;

void lata_machine_set_enter_tb(LataMachine *m,
                               void (*enter_tb)(void *env, void *code));

/*
 * Install the multi-TB dispatcher (loongemu/lata_dispatch.h): dispatch_once()
 * then serves cached host code from (entries, buckets, arena) instead of
 * calling the per-TB enter_tb hook every time. Caller owns all storage; the
 * cache keys on (pc, address space, exception level), so the same arena is
 * shared by every hart of this machine.
 */
bool lata_machine_install_dispatch(LataMachine *m, LataDispatch *dispatch,
                                   const LataDispatchOps *ops,
                                   void *ops_opaque, TbCacheEntry *entries,
                                   uint32_t *buckets, uint32_t capacity,
                                   uint8_t *arena, uint32_t arena_size);

/* `work` is split into one staging buffer per CPU. */
int lata_machine_init(LataMachine *m, uint8_t *ram, uint64_t ram_size,
                      uint32_t ncpu, uint8_t *work, uint32_t work_size);
void lata_machine_fini(LataMachine *m);
int lata_machine_load_firmware(LataMachine *m, const uint8_t *image,
                               uint64_t len);
int lata_machine_load_kernel(LataMachine *m, const uint8_t *image,
                             uint64_t len);
/*
 * The initial ramdisk: copied to LATA_MACHINE_INITRD_BASE and published
 * through /chosen (linux,initrd-start/end) by the next build_dtb. Returns 0
 * when the image does not fit in RAM.
 */
int lata_machine_load_initrd(LataMachine *m, const uint8_t *image,
                             uint64_t len);
/* Boot command line for /chosen/bootargs; empty restores the built-in
 * console default. Truncated at 255 bytes. */
void lata_machine_set_bootargs(LataMachine *m, const char *bootargs);
/*
 * Boot a loaded arm64 Image directly (no firmware): x0 = DTB address, PC =
 * the Image's load address, EL1h with DAIF masked (the arm64 boot
 * protocol). Returns 0 when no kernel is loaded.
 */
int lata_machine_boot_kernel(LataMachine *m);
int lata_machine_build_dtb(LataMachine *m);
/* Program the boot CPU: x0 = DTB address, PC = firmware entry, EL1h. */
int lata_machine_boot(LataMachine *m);
/* Cooperative dispatch of all online CPUs. Returns 1 on exit request,
 * 0 on a guest fault, 2 when max_tbs was reached. */
int lata_machine_run(LataMachine *m, uint32_t max_tbs);
/*
 * One CPU, in the calling thread. Same return codes as run_hart internally:
 * 1 = dispatched, 2 = yielded, 3 = STOP honoured (CPU offline),
 * 0 = failure and the machine is marked failed.
 */
int lata_machine_run_hart(LataMachine *m, uint32_t cpu_index, uint32_t max_tbs);
/* `ticks` advances the shared system counter (one tick at CNTFRQ,
 * not nanoseconds: the bare-metal driver converts first). */
void lata_machine_tick(LataMachine *m, uint64_t ticks);
/*
 * Deliver a pending GIC interrupt to `cpu_index`'s EL1 IRQ vector, at a
 * block boundary. A request that signals on this CPU (distributor enable,
 * routing, PMR and the running pre-emption level all apply - the same
 * arbitration the acknowledge uses) and an unmasked PSTATE.I enter
 * VBAR_EL1 + 0x280 with ESR 0 (the async-exception encoding); PSTATE.I
 * masked leaves the request pending and returns 0. Returns 1 when the
 * exception was taken. dispatch_once calls this before every block.
 */
int lata_machine_deliver_pending_irq(LataMachine *m, uint32_t cpu_index);
/* Makes progress possible on a parked CPU. */
void lata_machine_wake_hart(LataMachine *m, uint32_t cpu_index);
uint64_t lata_machine_wake_events(const LataMachine *m);
/*
 * The spin-table cpu-on primitive: park `cpu_index` on its release word
 * (already spinning in the guest model) and publish the entry address. The
 * CPU comes online and dispatches from `entry`. Returns 0 on bad arguments
 * or an already-online CPU.
 */
int lata_machine_cpu_on(LataMachine *m, uint32_t cpu_index, uint64_t entry);
/* The release word address of CPU i (what the DTB's cpu-release-addr says). */
uint64_t lata_machine_release_addr(uint32_t cpu_index);
/* The holding-pen entry the machine writes for CPU i (its reset PC while
 * parked). The pen polls the release word, WFEs while it is zero, and
 * branches to the entry it reads. */
uint64_t lata_machine_holding_pen_addr(uint32_t cpu_index);
/* SEV: wake every online-but-parked CPU (the event the guest's SEV
 * instruction names; the translator lowers it to this hook). */
void lata_machine_sev(LataMachine *m);

/* ---- Stage-1 MMU (guest sysregs -> arm64 walker -> SoftTLB) ------------ */

/* The EL1 system registers the MMU path consumes. The bare guest sets them
 * through this API (the translator lowers MSR/MRS of these encodings to it);
 * everything else stays untranslated. */
typedef enum LataSysReg {
    LATA_SYSREG_SCTLR_EL1 = 0,
    LATA_SYSREG_TCR_EL1,
    LATA_SYSREG_TTBR0_EL1,
    LATA_SYSREG_TTBR1_EL1,
    LATA_SYSREG_MAIR_EL1,
} LataSysReg;

/* TLBI operations the guest issues; each invalidates the SoftTLB. */
typedef enum LataTlbiOp {
    LATA_TLBI_VMALLE1 = 0, /* all of EL1&0 */
    LATA_TLBI_VAE1 = 1,    /* one VA (arg), current ASID */
    LATA_TLBI_ASIDE1 = 2,  /* one ASID (arg) */
} LataTlbiOp;

/* Write one of the MMU sysregs for CPU `cpu` (no effect on bad arguments). */
void lata_machine_sysreg_write(LataMachine *m, uint32_t cpu, LataSysReg reg,
                               uint64_t value);
uint64_t lata_machine_sysreg_read(LataMachine *m, uint32_t cpu,
                                  LataSysReg reg);
/* A TLBI from CPU `cpu`: drops the SoftTLB entries the operation names. */
void lata_machine_tlbi(LataMachine *m, uint32_t cpu, LataTlbiOp op,
                       uint64_t arg);
/* The guest code-change epoch: the machine's IC IVAU/IALLU hook bumps it.
 * Feed it to the dispatcher's smc_epoch query (the embedder's translate
 * context) so a guest instruction patch drops the TB cache. */
uint64_t lata_machine_smc_epoch(void);
/* Route the machine's guest memory through the Stage-1 walker: the checked
 * mem-ops become translating (MMU off = identity, as before) and the guest
 * fetch hook walks too. Call once after init, before dispatching. */
void lata_machine_mmu_ops_enable(LataMachine *m);
/* The translating ops themselves (defined in src/lata_mmu.c); dispatch_once
 * installs them on the bound context when mmu_ops_installed is set. */
extern const struct LataGuestMemOps lata_machine_guest_mem_ops;
/* The guest instruction-fetch hook (weak in the bare images; the MMU module
 * overrides it strongly: walk the fetch VA when the guest MMU is on). */
uint32_t lata_guest_ldl(uint64_t addr);
/* Guest MMIO routing: the exit device, the GIC frames and the per-CPU timer
 * bank. `cpu` is the accessing vCPU (it selects the banked GICC frame and the
 * timer bank, and is the SGIR sender identity). After a GIC write the machine
 * wakes every CPU whose interface now signals - this is how an SGI pulls a
 * parked CPU out of WFI. */
void lata_machine_mmio_write(LataMachine *m, uint32_t cpu, uint64_t pa,
                             unsigned size, uint64_t value);
uint64_t lata_machine_mmio_read(LataMachine *m, uint32_t cpu, uint64_t pa,
                                unsigned size);

/* Host-fault glue: a native fault on a translated span attributes itself and
 * enters the guest's own EL1 handler. Returns 0 when the host PC is not
 * inside any translated span. */
struct CPUARMState;
int lata_machine_host_fault(LataMachine *m, uint32_t cpu_index,
                            uintptr_t host_pc, uint32_t cause,
                            uint64_t badaddr, const uint64_t host_gprs[32],
                            const uint64_t host_fprs[32]);

#ifdef __cplusplus
}
#endif

#endif /* LOONGEMU_LATA_MACHINE_H */
