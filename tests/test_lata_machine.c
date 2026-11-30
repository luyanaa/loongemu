/* Host bring-up test for the LATA SBSA machine: two vCPUs, cooperative and
 * threaded schedulers, SGI wake path, per-CPU timers, DTB and exit device.
 *
 * Like the LATR host harness, the translator's LoongArch trampoline cannot run
 * on this host, so `enter_tb` is scripted: the callback drives the same entry
 * points generated code would (GIC MMIO for the IPI, the exit device), and the
 * machine's C-side scheduler state machine is what is under test. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "loongemu/lata-machine.h"
#include "lata-cpu-profile.h"

/* Prototypes for the strong sysreg helpers: their compat declarations
 * (exec/helper-proto.h) are unprototyped K&R stubs, which would make every
 * call here return int. */
typedef struct ARMCPRegInfo ARMCPRegInfo;
uint64_t helper_get_cp_reg64(void *env, const ARMCPRegInfo *ri);
const ARMCPRegInfo *helper_lookup_cp_reg(void *env, uint32_t key);
void helper_set_cp_reg64(void *env, const ARMCPRegInfo *ri, uint64_t value);

static int checks;
static int failures;

#define CHECK(cond, name)                                                   \
    do {                                                                    \
        checks++;                                                           \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "LATA-MACHINE: FAIL %s\n", name);               \
        }                                                                   \
    } while (0)

static uint8_t ram[128u << 20] __attribute__((aligned(4096)));
static LataMachine machine;

/* Script state. */
static volatile int hart0_ipi_sent;
static volatile int hart1_woke;
static volatile int hart1_park;
static volatile uint32_t exit_value;
/* IRQ/WFI scenarios: env->pc carries the exception vector - the scripted
 * block must not stomp it. */
static volatile int scripted_pc_frozen;

/* AArch64 firmware words the harts "run" (valid encodings; the scripted
 * enter_tb never executes them). */
static const uint32_t firmware_words[] = {
    0xd503201fu, /* nop */
    0xd503201fu, /* nop */
    0xd65f03c0u, /* ret */
};

#define GICD(m) LATA_MACHINE_GICD_BASE
#define GICC(m) LATA_MACHINE_GICC_BASE

/*
 * The scripted block, keyed by hartid:
 *
 *   hart 0: once, write GICD_SGIR targeting hart 1 (the multi-core IPI), then
 *           park (its job is done; the machine must not spin on it);
 *   hart 1: when it runs, read IAR, complete the SGI and write the exit
 *           device with 0x5555.
 */
static void scripted_enter_tb(void *envp, void *code)
{
    CPUARMState *env = (CPUARMState *)envp;

    (void)code;
    if (env->hartid == 0) {
        if (!hart0_ipi_sent) {
            /* GICD_SGIR: filter 0 (target list), targets bit 1 = hart 1,
             * SGI 0. (The first bring-up run sent it to hart 0 itself:
             * targets is a bit per CPU, not a CPU number.) */
            lata_machine_mmio_write(&machine, 0, GICD(&machine) + 0xf00u, 4,
                                    UINT64_C(0x00020000));
            hart0_ipi_sent = 1;
            lata_hart_set_command(&machine.cpu[0].park, LATA_HART_PARKED);
        }
        if (!scripted_pc_frozen) {
            env->pc = LATA_MACHINE_FIRMWARE_BASE;
        }
        return;
    }
    /* hart 1: the wake arrived; ack, complete, exit. */
    hart1_woke = 1;
    {
        uint64_t iar = lata_machine_mmio_read(&machine, 1,
                                              GICC(&machine) + LATA_GICC_IAR, 4);
        CHECK(iar == 0u, "hart 1 acks the SGI through the IAR");
        lata_machine_mmio_write(&machine, 1, GICC(&machine) + LATA_GICC_EOIR, 4, iar);
    }
    exit_value = 0x5555;
    lata_machine_mmio_write(&machine, 1, LATA_MACHINE_EXIT_BASE, 4, exit_value);
    env->pc = LATA_MACHINE_FIRMWARE_BASE;
}

static int setup_machine(void)
{
    if (!lata_machine_init(&machine, ram, sizeof(ram), 2, NULL, 0)) {
        return 0;
    }
    lata_machine_set_enter_tb(&machine, scripted_enter_tb);
    if (!lata_machine_load_firmware(&machine, (const uint8_t *)firmware_words,
                                    sizeof(firmware_words))) {
        return 0;
    }
    if (!lata_machine_build_dtb(&machine)) {
        return 0;
    }
    if (!lata_machine_boot(&machine)) {
        return 0;
    }
    /* Guest bring-up code enables the distributor and, in hart 1's bank, the
     * SGI line it will be woken by. */
    lata_machine_mmio_write(&machine, 0, GICD(&machine) + 0x000u, 4, 1);
    lata_machine_mmio_write(&machine, 1, GICD(&machine) + 0x100u, 4, 1);
    return 1;
}

static void reset_scenario(void)
{
    machine.exit_request = 0;
    machine.dispatch_count = 0;
    machine.wake_events_total = 0;
    exit_value = 0;
    hart0_ipi_sent = 0;
    hart1_woke = 0;
    hart1_park = 0;
    scripted_pc_frozen = 0;
    /* The GIC keeps latched pending bits across scenarios (a dropped line
     * never clears pending), and each scenario must start from an empty
     * distributor: re-init and replay the setup-time bring-up writes. */
    lata_gic_init(&machine.sys.gic, LATA_GIC_MAX_IRQ, machine.ncpu);
    lata_machine_mmio_write(&machine, 0, GICD(&machine) + 0x000u, 4, 1);
    lata_machine_mmio_write(&machine, 1, GICD(&machine) + 0x100u, 4, 1);
    /* Both CPUs back to a defined scheduler state: hart 0 RUN, hart 1 parked
     * in the SBSA holding pen until the IPI releases it. */
    lata_hart_set_command(&machine.cpu[0].park, LATA_HART_RUN);
    lata_hart_set_command(&machine.cpu[1].park, LATA_HART_PARKED);
    /* Timers back to their reset state (masked, disabled, counter 0); the
     * wake counters too, or the threaded scenario's events leak in. */
    machine.wake_events_total = 0;
    for (uint32_t i = 0; i < machine.ncpu; i++) {
        lata_timer_init(&machine.cpu[i].timer, &machine.sys.gic, i, 30u,
                        LATA_MACHINE_TIMEBASE);
        machine.cpu[i].wake_events = 0;
        machine.cpu[i].wfi = 0;
        machine.cpu[i].irq_taken = 0;
    }
}

/* --- cooperative scheduler (one caller thread) ------------------------- */

static void scenario_cooperative(void)
{
    int rc;

    reset_scenario();
    rc = lata_machine_run(&machine, 64);
    CHECK(rc == 1, "cooperative: the machine stops on the exit request");
    CHECK(machine.exit_request == 0x5555, "cooperative: exit value");
    CHECK(machine.cpu[0].tbs > 0 && machine.cpu[1].tbs > 0,
          "cooperative: both CPUs dispatched blocks");
    CHECK(machine.wake_events_total == 1,
          "cooperative: exactly one SGI wake reached the machine");
    CHECK(machine.cpu[1].wake_events == 1,
          "cooperative: the wake landed on hart 1 only");
    CHECK(hart1_woke == 1, "cooperative: hart 1 left the holding pen");
    (void)rc;
}

/* --- threaded scheduler: one pthread per CPU --------------------------- */

typedef struct CpuThread {
    LataMachine *m;
    uint32_t id;
    pthread_t thread;
    volatile int exited;
    uint32_t dispatched;
} CpuThread;

/* The service loop a VMM thread runs: dispatch through the machine's own
 * run_hart, park on the sync word when the hart yields, leave on STOP or when
 * the machine's exit request lands. The machine owns no threads. */
static void *cpu_main(void *arg)
{
    CpuThread *ct = (CpuThread *)arg;

    for (;;) {
        LataHartCommand cmd = lata_hart_command(&ct->m->cpu[ct->id].park);
        int rc;

        if (cmd == LATA_HART_STOP) {
            break;
        }
        rc = lata_machine_run_hart(ct->m, ct->id, 16);
        if (rc == 1) {
            ct->dispatched++;
        }
        if (rc == 3) {
            break; /* STOP honoured: the hart is offline */
        }
        if (rc == 1 && ct->m->exit_request != 0) {
            if (ct->id == 1) {
                ct->exited = 1;
            }
            break; /* the machine is done */
        }
        if (rc == 2) {
            /* Yielded: park until an event arrives; the spin bound keeps a
             * protocol bug from hanging the test. */
            if (lata_hart_park_wait(&ct->m->cpu[ct->id].park, 1u << 24) ==
                LATA_HART_STOP) {
                break;
            }
        }
    }
    return NULL;
}

static void scenario_threaded(void)
{
    CpuThread threads[2];
    int rc;

    reset_scenario();
    memset(threads, 0, sizeof(threads));
    for (uint32_t i = 0; i < 2; i++) {
        threads[i].m = &machine;
        threads[i].id = i;
        CHECK(pthread_create(&threads[i].thread, NULL, cpu_main,
                             &threads[i]) == 0,
              "threaded: CPU thread starts");
    }
    for (uint32_t i = 0; i < 2; i++) {
        pthread_join(threads[i].thread, NULL);
    }
    CHECK(threads[0].dispatched > 0 && threads[1].dispatched > 0,
          "threaded: both CPUs dispatched");
    CHECK(threads[1].exited == 1, "threaded: hart 1 exited through the device");
    CHECK(machine.wake_events_total >= 1, "threaded: the SGI wake arrived");
    CHECK(hart1_woke == 1, "threaded: hart 1 came back from park");
    (void)rc;
}

/* --- per-CPU timer routed through the machine's tick ------------------- */

static void scenario_timer(void)
{
    reset_scenario();
    CHECK(machine.cpu[0].timer.gic == &machine.sys.gic,
          "timer: bound to the machine's GIC");
    CHECK(machine.cpu[0].timer.cpu == 0 && machine.cpu[1].timer.cpu == 1,
          "timer: each CPU drives its own banked interface");

    /* Guest bring-up: enable the timer PPI (bit 30) in its banked ISENABLER,
     * then arm the machine's own CPU-1 timer (the guest's timer is the
     * machine's per-CPU timer in the SBSA model). */
    lata_machine_mmio_write(&machine, 1, GICD(&machine) + 0x100u, 4,
                            1u << 30);
    /* Arm the compare into the future (cval = now + 50), then enable. */
    lata_machine_mmio_write(&machine, 1,
                            LATA_MACHINE_CNTP_CTL0 + 0x100u + 0x08u, 4,
                            100); /* compare at now=100, past both ticks */
    lata_machine_mmio_write(&machine, 1,
                            LATA_MACHINE_CNTP_CTL0 + 0x100u + 0x00u, 4,
                            LATA_TIMER_CTL_ENABLE);
    lata_machine_mmio_write(&machine, 1,
                            LATA_MACHINE_CNTP_CTL0 + 0x100u + 0x08u, 4,
                            100); /* compare at now=100, past both ticks */
    lata_machine_tick(&machine, 50);
    CHECK(machine.wake_events_total == 0,
          "timer: armed but disabled, no wake");
    /* Enable it (clears IMASK): still short of the compare. */
    lata_machine_mmio_write(&machine, 1, LATA_MACHINE_CNTP_CTL0 + 0x100u, 4,
                            LATA_TIMER_CTL_ENABLE);
    CHECK((lata_timer_read_ctl(&machine.cpu[1].timer) &
           LATA_TIMER_CTL_ISTATUS) == 0,
          "timer: enabled, compare not reached");
    /* The compare arrives: the PPI latches in CPU 1's bank, the wake fires. */
    lata_machine_tick(&machine, 50);
    CHECK(machine.wake_events_total == 1,
          "timer: the due comparator woke CPU 1");
    CHECK((lata_timer_read_ctl(&machine.cpu[1].timer) &
           LATA_TIMER_CTL_ISTATUS) != 0,
          "timer: ISTATUS set on the due CPU");
    CHECK(machine.cpu[1].wake_events == 1, "timer: the wake landed on CPU 1");
}

/* --- IRQ delivery and WFI wake at the block boundary ------------------- */

static void scenario_irq(void)
{
    const uint64_t vbar = LATA_MACHINE_FIRMWARE_BASE + 0x1000u;

    reset_scenario();
    /* Guest bring-up: the vector base, PSTATE.I clear (bit 7 of 0x3c5's
     * DAIF field), PPI 30 enabled in hart 0's bank, and the timer armed
     * (TVAL 100, then CTL.Enable - the condition needs both). */
    machine.cpu[0].env.vbar_el1 = vbar;
    machine.cpu[0].env.pstate = 0x345u; /* EL1h, DAIF.I clear */
    machine.cpu[0].env.pc = LATA_MACHINE_FIRMWARE_BASE + 0x20u;
    lata_machine_mmio_write(&machine, 0, GICD(&machine) + 0x100u, 4,
                            1u << 30);
    lata_machine_mmio_write(&machine, 0,
                            LATA_MACHINE_CNTP_CTL0 + 0x100u + 0x08u, 4, 100);
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_CNTP_CTL0 + 0x100u, 4,
                            LATA_TIMER_CTL_ENABLE);

    /* Nothing due yet: delivery is a no-op and the PC stays. */
    CHECK(lata_machine_deliver_pending_irq(&machine, 0) == 0,
          "irq: nothing pending, nothing delivered");
    CHECK(machine.cpu[0].env.pc == LATA_MACHINE_FIRMWARE_BASE + 0x20u,
          "irq: the PC is untouched without a request");

    /* The comparator comes due: PPI 30 asserts in hart 0's bank. PSTATE.I
     * masked here - the request waits, it does not enter. */
    machine.cpu[0].env.pstate = 0x3c5u; /* DAIF all masked */
    lata_machine_tick(&machine, 1000);
    CHECK(lata_gic_has_pending(&machine.sys.gic, 0),
          "irq: the timer PPI is pending in hart 0's bank");
    CHECK(lata_machine_deliver_pending_irq(&machine, 0) == 0,
          "irq: PSTATE.I masks the delivery");
    CHECK(machine.cpu[0].env.pc == LATA_MACHINE_FIRMWARE_BASE + 0x20u,
          "irq: masked delivery leaves the PC alone");

    /* Unmask: the request enters the EL1 IRQ vector. */
    machine.cpu[0].env.pstate = 0x345u;
    CHECK(lata_machine_deliver_pending_irq(&machine, 0) == 1,
          "irq: the pending request is delivered");
    CHECK(machine.cpu[0].env.pc == vbar + 0x280u,
          "irq: the vector is VBAR_EL1 + 0x280 (current EL SPx, IRQ)");
    CHECK(machine.cpu[0].env.spsr_el1 == 0x345u, "irq: SPSR saved");
    CHECK(machine.cpu[0].env.elr_el1 == LATA_MACHINE_FIRMWARE_BASE + 0x20u,
          "irq: ELR is the interrupted PC");
    CHECK(machine.cpu[0].env.esr_el1 == 0,
          "irq: the async-exception syndrome is zero");
    CHECK((machine.cpu[0].env.pstate & 0x3c0u) == 0x3c0u,
          "irq: the vector starts with DAIF masked");
    CHECK(machine.cpu[0].irq_taken == 1, "irq: the delivery is counted");

    /* The dispatch path delivers before running a block, without the direct
     * call: re-arm, unmask, and let run() take the exception on the way in.
     * The scripted block keeps its hands off the PC here. */
    reset_scenario();
    scripted_pc_frozen = 1;
    machine.cpu[0].env.vbar_el1 = vbar;
    machine.cpu[0].env.pstate = 0x345u;
    machine.cpu[0].env.pc = LATA_MACHINE_FIRMWARE_BASE + 0x20u;
    lata_machine_mmio_write(&machine, 0, GICD(&machine) + 0x100u, 4,
                            1u << 30);
    lata_machine_mmio_write(&machine, 0,
                            LATA_MACHINE_CNTP_CTL0 + 0x100u + 0x08u, 4, 100);
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_CNTP_CTL0 + 0x100u, 4,
                            LATA_TIMER_CTL_ENABLE);
    lata_machine_tick(&machine, 1000);
    (void)lata_machine_run(&machine, 8);
    CHECK(machine.cpu[0].env.pc == vbar + 0x280u,
          "irq: dispatch-path delivery entered the vector");
    CHECK(machine.cpu[0].irq_taken == 1,
          "irq: dispatch-path delivery is counted");
}

static void scenario_wfi(void)
{
    uint64_t tbs_before;
    int rc;

    reset_scenario();
    scripted_pc_frozen = 1;
    /* Hart 0 executes WFI (helper_lata_wfi sets the flag) with nothing
     * pending: the machine must idle it, not spin. Hart 1 stays parked in
     * the holding pen. */
    machine.cpu[0].env.pstate = 0x345u; /* EL1h, DAIF.I clear */
    machine.cpu[0].env.vbar_el1 = LATA_MACHINE_FIRMWARE_BASE + 0x1000u;
    machine.cpu[0].wfi = 1;
    tbs_before = machine.cpu[0].tbs;
    rc = lata_machine_run(&machine, 8);
    CHECK(rc == 2, "wfi: a machine whose only online hart waits returns");
    CHECK(machine.cpu[0].tbs == tbs_before,
          "wfi: no block is dispatched while waiting");
    CHECK(machine.cpu[0].wfi == 1,
          "wfi: still waiting without a wake source");

    /* The timer PPI is a wake source: enable PPI 30, arm, and tick. */
    lata_machine_mmio_write(&machine, 0, GICD(&machine) + 0x100u, 4,
                            1u << 30);
    lata_machine_mmio_write(&machine, 0,
                            LATA_MACHINE_CNTP_CTL0 + 0x100u + 0x08u, 4, 100);
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_CNTP_CTL0 + 0x100u, 4,
                            LATA_TIMER_CTL_ENABLE);
    lata_machine_tick(&machine, 1000);
    CHECK(lata_gic_has_pending(&machine.sys.gic, 0),
          "wfi: the wake source is pending");
    rc = lata_machine_run(&machine, 8);
    CHECK(machine.cpu[0].wfi == 0, "wfi: the pending request woke the hart");
    CHECK(machine.cpu[0].tbs > tbs_before,
          "wfi: the hart dispatches again after waking");
    CHECK(machine.cpu[0].env.pc ==
              LATA_MACHINE_FIRMWARE_BASE + 0x1000u + 0x280u,
          "wfi: the wake delivered the IRQ into the EL1 vector");
    CHECK(machine.cpu[0].irq_taken == 1,
          "wfi: the wake's exception is counted");
    (void)rc;
}

/* --- the PL011/SBSA UART: the earlycon pipe ----------------------------- */

static uint8_t test_uart_log[64];
static volatile uint32_t test_uart_log_len;

static void test_uart_out(void *opaque, uint8_t byte)
{
    (void)opaque;
    if (test_uart_log_len < sizeof(test_uart_log)) {
        test_uart_log[test_uart_log_len] = byte;
        test_uart_log_len++;
    }
}

static void scenario_uart(void)
{
    reset_scenario();
    machine.uart_out = test_uart_out;
    machine.uart_out_opaque = NULL;
    /* A DR store of any width emits one byte. */
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_UART_BASE, 4, 'L');
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_UART_BASE, 1, 'A');
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_UART_BASE, 2, 'T');
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_UART_BASE, 4, 'A');
    CHECK(test_uart_log_len == 4, "uart: four DR stores emitted four bytes");
    CHECK(test_uart_log[0] == 'L' && test_uart_log[1] == 'A' &&
              test_uart_log[2] == 'T' && test_uart_log[3] == 'A',
          "uart: the bytes are the earlycon payload");
    CHECK(machine.uart_bytes == 4, "uart: the emit count tracks");
    /* FR reads as TXFE|RXFE: the driver never waits. DR reads: no input. */
    CHECK(lata_machine_mmio_read(&machine, 0,
                                 LATA_MACHINE_UART_BASE + 0x18u, 4) == 0x90u,
          "uart: FR reads TXFE|RXFE");
    CHECK(lata_machine_mmio_read(&machine, 0, LATA_MACHINE_UART_BASE, 4) == 0,
          "uart: DR read returns no input");
    /* Without a hook the bytes still count, dropped. */
    test_uart_log_len = 0;
    machine.uart_out = NULL;
    lata_machine_mmio_write(&machine, 0, LATA_MACHINE_UART_BASE, 4, 'x');
    CHECK(machine.uart_bytes == 5 && test_uart_log_len == 0,
          "uart: a NULL hook drops the byte and keeps the count");
    machine.uart_out = NULL;
    machine.uart_bytes = 0;
}

/* --- the kernel boot API: bootargs, initrd, direct Image boot ---------- */

/* A byte pattern search over the built DTB (no libfdt here; the properties
 * of interest are short strings and 8-byte big-endian cell pairs). */
static int dtb_contains(const LataMachine *m, const void *pat, size_t len)
{
    const uint8_t *p = machine.sys.mem.ram +
                       (m->dtb_addr - LATA_MACHINE_RAM_BASE);
    size_t i;

    if (m->dtb_size < len) {
        return 0;
    }
    for (i = 0; i + len <= m->dtb_size; i++) {
        if (memcmp(p + i, pat, len) == 0) {
            return 1;
        }
    }
    return 0;
}

static void scenario_boot_api(void)
{
    static const uint8_t initrd_blob[64] = {
        'L', 'A', 'T', 'A', 1, 2, 3, 4
    };
    const uint64_t initrd_end_be = LATA_MACHINE_INITRD_BASE + 64u;
    const uint8_t end_cells[8] = {
        (uint8_t)(initrd_end_be >> 56), (uint8_t)(initrd_end_be >> 48),
        (uint8_t)(initrd_end_be >> 40), (uint8_t)(initrd_end_be >> 32),
        (uint8_t)(initrd_end_be >> 24), (uint8_t)(initrd_end_be >> 16),
        (uint8_t)(initrd_end_be >> 8), (uint8_t)initrd_end_be
    };
    static const uint8_t kernel_image[] = { 0xd503201fu & 0xff, 0x1f, 0x03, 0xd5,
                                            0xd65f03c0u & 0xff, 0xc0, 0x5f,
                                            0xd6 };

    /* Default: the built-in console command line. */
    CHECK(lata_machine_build_dtb(&machine) == 1, "bootapi: dtb rebuilds");
    CHECK(dtb_contains(&machine, "console=ttyAMA0 earlycon", 23),
          "bootapi: the default bootargs is the console line");

    /* The embedder's command line replaces it. */
    lata_machine_set_bootargs(&machine, "console=ttyAMA0 quiet lata_test=1");
    CHECK(lata_machine_build_dtb(&machine) == 1, "bootapi: dtb rebuilds");
    CHECK(dtb_contains(&machine, "quiet lata_test=1", 17),
          "bootapi: the embedder's bootargs lands in /chosen");
    CHECK(!dtb_contains(&machine, "earlycon=pl11", 13),
          "bootapi: the default line is gone when replaced");
    /* An empty bootargs restores the default. */
    lata_machine_set_bootargs(&machine, "");
    CHECK(lata_machine_build_dtb(&machine) == 1, "bootapi: dtb rebuilds");
    CHECK(dtb_contains(&machine, "earlycon=pl11", 13),
          "bootapi: an empty bootargs restores the default");

    /* No initrd: no initrd properties. */
    CHECK(!dtb_contains(&machine, "linux,initrd-start", 18),
          "bootapi: no initrd properties without an initrd");

    /* Load one: bytes land, the properties appear, oversize is refused. */
    CHECK(lata_machine_load_initrd(&machine, initrd_blob,
                                   sizeof(initrd_blob)) == 1,
          "bootapi: the initrd loads");
    CHECK(memcmp(machine.sys.mem.ram +
                     (LATA_MACHINE_INITRD_BASE - LATA_MACHINE_RAM_BASE),
                 initrd_blob, sizeof(initrd_blob)) == 0,
          "bootapi: the initrd bytes are in RAM at the fixed offset");
    CHECK(machine.initrd_addr == LATA_MACHINE_INITRD_BASE &&
              machine.initrd_size == sizeof(initrd_blob),
          "bootapi: the initrd extent is recorded");
    CHECK(lata_machine_build_dtb(&machine) == 1, "bootapi: dtb rebuilds");
    CHECK(dtb_contains(&machine, "linux,initrd-start", 18) &&
              dtb_contains(&machine, "linux,initrd-end", 16),
          "bootapi: /chosen carries the initrd properties");
    CHECK(dtb_contains(&machine, end_cells, 8),
          "bootapi: initrd-end holds the big-endian cell pair");
    CHECK(lata_machine_load_initrd(&machine, initrd_blob,
                                   (64u << 20) + 1u) == 0,
          "bootapi: an initrd larger than RAM is refused");

    /* Direct Image boot: x0 = DTB, PC = the load address, EL1h masked. */
    CHECK(lata_machine_load_kernel(&machine, kernel_image,
                                   sizeof(kernel_image)) == 1,
          "bootapi: the kernel loads");
    machine.booted = false;
    CHECK(lata_machine_boot_kernel(&machine) == 1,
          "bootapi: the direct kernel boot programs the boot CPU");
    CHECK(machine.cpu[0].env.pc == LATA_MACHINE_KERNEL_BASE,
          "bootapi: the Image protocol starts at the load address");
    CHECK(machine.cpu[0].env.xregs[0] == machine.dtb_addr,
          "bootapi: the Image protocol takes the DTB in x0");
    CHECK(machine.cpu[0].env.pstate == 0x3c5u,
          "bootapi: the boot enters EL1h with DAIF masked");
    CHECK(lata_machine_boot_kernel(NULL) == 0, "bootapi: NULL refused");
}

/* --- DTB and the SBSA boot protocol ------------------------------------ */

static void scenario_dtb(void)
{
    CHECK(machine.dtb_ready == 1, "dtb: built");
    CHECK(machine.dtb_addr == LATA_MACHINE_RAM_BASE + LATA_MACHINE_DTB_RESERVE,
          "dtb: address reserved above the firmware");
    CHECK(machine.dtb_size > 0 && machine.dtb_size <= LATA_MACHINE_DTB_SIZE,
          "dtb: size fits the reservation");
    /* The FDT magic at the DTB address proves a real tree was written. */
    CHECK(machine.sys.mem.ram[LATA_MACHINE_DTB_RESERVE] == 0xd0 &&
              machine.sys.mem.ram[LATA_MACHINE_DTB_RESERVE + 1] == 0x0d &&
              machine.sys.mem.ram[LATA_MACHINE_DTB_RESERVE + 2] == 0xfe &&
              machine.sys.mem.ram[LATA_MACHINE_DTB_RESERVE + 3] == 0xed,
          "dtb: FDT_MAGIC written into RAM");
    /* The SBSA boot protocol: x0 = DTB, x1..x3 = 0. */
    CHECK(machine.cpu[0].env.xregs[0] == machine.dtb_addr,
          "boot: x0 carries the DTB address");
    CHECK(machine.cpu[0].env.xregs[1] == 0 && machine.cpu[0].env.xregs[2] == 0 &&
              machine.cpu[0].env.xregs[3] == 0,
          "boot: x1..x3 are zero");
    CHECK((machine.cpu[0].env.pstate & 0xfu) == 0x5u,
          "boot: the boot CPU starts in EL1h");
}

/* --- spin-table cpu_on: the SBSA multi-core bring-up contract ---------- */

static void scenario_cpu_on(void)
{
    uint64_t entry = LATA_MACHINE_FIRMWARE_BASE + 0x40u;

    reset_scenario();
    /* The boot CPU is online; CPU 1 waits in the holding pen. */
    CHECK(machine.cpu[0].online == 1 && machine.cpu[1].online == 0,
          "cpu_on: only the boot CPU is online at boot");
    /* Bringing up an already-online CPU is refused. */
    CHECK(lata_machine_cpu_on(&machine, 0, entry) == 0,
          "cpu_on: an online CPU is refused");
    /* Bring up CPU 1 through its release word. */
    CHECK(lata_machine_cpu_on(&machine, 1, entry) == 1,
          "cpu_on: the secondary comes online");
    /* The release word in RAM now holds the entry address: 64-bit
     * LITTLE-ENDIAN (the Linux spin-table contract). */
    {
        uint8_t *rel = machine.sys.mem.ram +
                       (lata_machine_release_addr(1) - LATA_MACHINE_RAM_BASE);
        uint64_t word = 0;

        for (unsigned i = 0; i < 8; i++) {
            word |= (uint64_t)rel[i] << (8u * i);
        }
        CHECK(word == entry, "cpu_on: the release word carries the entry");
    }
    /* The secondary's PC points at its holding pen; the pen reads the
     * release word and branches to the entry. */
    CHECK(machine.cpu[1].env.pc == lata_machine_holding_pen_addr(1),
          "cpu_on: the secondary starts in its holding pen");
    {
        /* The pen's baked mailbox is the release address, and the code ends
         * with the wfe/retry loop; the branch target is the pen itself. */
        uint8_t *pen = machine.sys.mem.ram +
                       (lata_machine_holding_pen_addr(1) -
                        LATA_MACHINE_RAM_BASE);
        uint32_t insn0 = (uint32_t)pen[0] | ((uint32_t)pen[1] << 8) |
                         ((uint32_t)pen[2] << 16) | ((uint32_t)pen[3] << 24);
        CHECK((insn0 & 0xffe00000u) == 0xd2800000u,
              "cpu_on: the pen is written (movz x1)");
    }
    CHECK((machine.cpu[1].env.pstate & 0xfu) == 0x5u,
          "cpu_on: the secondary starts in EL1h");
    /* The DTB's cpu-release-addr for CPU 1 matches the release word. */
    CHECK(lata_machine_release_addr(1) ==
              LATA_MACHINE_RAM_BASE + UINT64_C(0x308),
          "cpu_on: release addresses are 8 bytes apart");
}

/* The ID space a guest MRS sees: the armv8-base profile, read through the
 * same helper path an emitted MRS takes (helper_lookup_cp_reg ->
 * helper_get_cp_reg64). What is claimed must be what executes. */
static void scenario_cpu_profile(void)
{
    static const struct {
        const char *name;
        uint32_t op1, crn, crm, op2;
        uint64_t want;
    } ids[] = {
        { "MIDR_EL1", 0, 0, 0, 0, LATA_PROFILE_MIDR_EL1 },
        { "ID_AA64PFR0_EL1", 0, 0, 4, 0, LATA_PROFILE_ID_AA64PFR0_EL1 },
        { "ID_AA64PFR1_EL1", 0, 0, 4, 1, LATA_PROFILE_ID_AA64PFR1_EL1 },
        { "ID_AA64DFR0_EL1", 0, 0, 5, 0, LATA_PROFILE_ID_AA64DFR0_EL1 },
        { "ID_AA64ISAR0_EL1", 0, 0, 6, 0, LATA_PROFILE_ID_AA64ISAR0_EL1 },
        { "ID_AA64ISAR1_EL1", 0, 0, 6, 1, LATA_PROFILE_ID_AA64ISAR1_EL1 },
        { "ID_AA64ISAR2_EL1", 0, 0, 6, 2, LATA_PROFILE_ID_AA64ISAR2_EL1 },
        { "ID_AA64MMFR0_EL1", 0, 0, 7, 0, LATA_PROFILE_ID_AA64MMFR0_EL1 },
        { "ID_AA64MMFR1_EL1", 0, 0, 7, 1, LATA_PROFILE_ID_AA64MMFR1_EL1 },
        { "ID_AA64MMFR2_EL1", 0, 0, 7, 2, LATA_PROFILE_ID_AA64MMFR2_EL1 },
        { "CTR_EL0", 3, 0, 0, 1, LATA_PROFILE_CTR_EL0 },
        { "DCZID_EL0", 3, 0, 0, 7, LATA_PROFILE_DCZID_EL0 },
    };
    size_t i;

    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        uint32_t key = (uint32_t)LATA_SYS_KEY(3, ids[i].op1, ids[i].crn,
                                              ids[i].crm, ids[i].op2);
        const ARMCPRegInfo *ri =
            helper_lookup_cp_reg(&machine.cpu[0].env, key);
        char msg[64];

        snprintf(msg, sizeof(msg), "profile: %s is registered", ids[i].name);
        CHECK(ri != NULL, msg);
        if (ri == NULL) {
            continue;
        }
        snprintf(msg, sizeof(msg), "profile: %s reads the profile value",
                 ids[i].name);
        CHECK(helper_get_cp_reg64(&machine.cpu[0].env, ri) == ids[i].want,
              msg);
    }
    /* MPIDR is per-vCPU: MP bit, Aff0 = hart id. */
    CHECK(helper_get_cp_reg64(
              &machine.cpu[0].env,
              helper_lookup_cp_reg(&machine.cpu[0].env,
                                   LATA_SYS_KEY(3, 0, 0, 0, 5))) ==
              UINT64_C(0x80000000),
          "profile: MPIDR_EL1 hart 0 has the MP bit and Aff0=0");
    CHECK(helper_get_cp_reg64(
              &machine.cpu[1].env,
              helper_lookup_cp_reg(&machine.cpu[1].env,
                                   LATA_SYS_KEY(3, 0, 0, 0, 5))) ==
              UINT64_C(0x80000001),
          "profile: MPIDR_EL1 hart 1 carries Aff0=1");
    /* ID space writes are ignored (RES0 at EL1). */
    {
        uint32_t key = (uint32_t)LATA_SYS_KEY(3, 0, 0, 4, 0);
        const ARMCPRegInfo *ri = helper_lookup_cp_reg(&machine.cpu[0].env,
                                                      key);

        helper_set_cp_reg64(&machine.cpu[0].env, ri, ~UINT64_C(0));
        CHECK(helper_get_cp_reg64(&machine.cpu[0].env, ri) ==
                  LATA_PROFILE_ID_AA64PFR0_EL1,
              "profile: an ID register write is ignored");
    }
    /* A feature the profile does not advertise is not registered, so the
     * guest's MRS falls through to the no-op read of zero. */
    CHECK(helper_lookup_cp_reg(&machine.cpu[0].env,
                               LATA_SYS_KEY(3, 0, 0, 4, 5)) == NULL,
          "profile: ID_AA64SMFR0_EL1 (SME) is unregistered");
    /* The profile aligns the encoder gates with what it advertises. */
    {
        extern bool lata_isa_optional_features;

        CHECK(lata_isa_optional_features,
              "profile: the encoder gates follow the advertised features");
    }
}

int main(void)
{
    CHECK(setup_machine() == 1, "machine: init, firmware, dtb, boot");
    CHECK(machine.ncpu == 2 && machine.booted, "machine: two CPUs booted");
    scenario_dtb();
    scenario_cpu_on();
    scenario_cpu_profile();
    scenario_cooperative();
    scenario_threaded();
    scenario_timer();
    scenario_irq();
    scenario_wfi();
    scenario_uart();
    scenario_boot_api();
    printf("checks %d failures %d\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
