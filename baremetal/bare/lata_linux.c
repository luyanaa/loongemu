/*
 * Bare-metal LoongArch driver: boot the real AArch64 Linux Image through the
 * LATA SBSA machine, and chase earlycon.
 *
 * Local-only (never part of CI): the kernel is a distribution artifact, not
 * vendored. The Makefile downloads Alpine's aarch64 vmlinuz-virt + the
 * initramfs, strips the EFI zboot container, and embeds both via
 * lata_linux_blob.S / lata_linux_initrd_blob.S.
 *
 * Boot path: machine_init(1 CPU) -> load_kernel(Image) -> load_initrd ->
 * set_bootargs -> build_dtb -> boot_kernel (the arm64 Image protocol: x0 =
 * DTB, PC = the load address, EL1h, DAIF masked). The run loop reports
 * progress, mirrors the guest's earlycon bytes to the host UART, scans them
 * for boot milestones (the same contract as the LATR Linux harness), and
 * ends the boot on "Run /init" or a panic.
 *
 * The kernel turns its MMU on inside head.S, so this image installs the
 * translating guest mem-ops (Stage-1 walker + SoftTLB) before the first
 * block dispatches.
 */
#include <string.h>

#include "exec/exec-all.h"
#include "tcg/tcg.h"
#include "loongemu/lata-machine.h"
#include "lata-dispatch.h"
#include "lata-mem.h"

/* The real translator pipeline, linked from the LATA core. */
extern void lata_tr_data_init(void *env);
extern int tr_ir2_assemble(const void *code_start_addr);
extern bool tr_ir2_generate(TranslationBlock *tb);
extern void tr_init(void *tb);
extern void tr_fini(void);
extern void target_disasm(TranslationBlock *tb, int *max_insns, CPUState *cpu);
extern uint64_t context_switch_bt_to_native;

extern int lata_gen_prologue(void *tcg_ctx);
extern int lata_gen_epilogue(void *tcg_ctx);

/* Supplied by lata_linux_blob.S / lata_linux_initrd_blob.S. */
extern const uint8_t lata_linux_image[];
extern const uint8_t lata_linux_image_end[];
extern const uint8_t lata_initrd_image[];
extern const uint8_t lata_initrd_image_end[];

extern void lata_enter_compiled_tb(void *opaque, uint64_t pc, void *code_addr);
extern const LataDispatchOps *lata_translate_ops(LataTranslateCtx *ctx,
                                                 bool (*halt)(void *),
                                                 void *unused);

void latx_bare_uart_putc(int c);
void latx_bare_uart_puts(const char *s);

/* The LATA core's logging paths reference stderr; the freestanding image
 * defines it as a null sink (the SMP image does the same). */
void *stderr;

/* The bare image's UART, wired by hand (the SMP image uses the same pair).
 * Declared-but-undefined here would silently bind the core's weak no-op
 * stubs and swallow every milestone report. */
#define UART0_THR ((volatile unsigned char *)0x1fe001e0)
void latx_bare_uart_putc(int c) { *UART0_THR = (unsigned char)c; }
void latx_bare_uart_puts(const char *s)
{
    while (*s) {
        latx_bare_uart_putc(*s++);
    }
}

/* Guest RAM: 768 MiB - the Image is 34 MB, the initramfs 9 MB, and Linux
 * sizes its allocator from the RAM it is told about; a 128 MiB machine dies
 * inside mem_init looking like a translator bug (the same lesson the LATR
 * harness recorded). */
#ifndef GUEST_RAM_MIB
#define GUEST_RAM_MIB 768
#endif
#define GUEST_RAM_SIZE ((uint64_t)GUEST_RAM_MIB << 20)

/* Blocks between progress lines. */
#ifndef PROGRESS_EVERY
#define PROGRESS_EVERY 20000u
#endif
/* 0 = run until the milestone exit (the watchdog ends a wedge). */
#ifndef STEP_BUDGET
#define STEP_BUDGET 0u
#endif

static uint8_t machine_ram[GUEST_RAM_SIZE]
    __attribute__((section(".machine_ram"), aligned(4096)));
static uint8_t machine_work[8u << 20] __attribute__((aligned(4096)));

static LataMachine machine;
static LataDispatch drv_dispatch;
static LataTranslateCtx drv_tctx;
static TbCacheEntry drv_entries[256];
static uint32_t drv_buckets[256];
static uint8_t drv_arena[1024u * 1024u] __attribute__((aligned(4096)));
static const LataDispatchOps *drv_ops;
static TranslationBlock drv_tb;
static CPUState drv_cpu;

/* The earlycon log ring: what the guest console wrote, scanned for
 * milestones. Capped; the scan rescan cost is bounded by the cap. */
#define LOG_CAP (128u * 1024u)
static uint8_t g_log[LOG_CAP];
static volatile uint32_t g_log_len;

/* Boot milestones, recognised in the kernel's own console output, in boot
 * order; the run reports `lata-linux: milestone-level=N`, and the Makefile
 * gate compares it against LATA_LINUX_MIN_LEVEL. */
static const struct {
    const char *marker;
    const char *name;
} milestones[] = {
    { "Booting Linux", "start_kernel" },
    { "earlycon: pl11", "earlycon" },
    { "Linux version", "linux_version" },
    { "Machine model", "machine_model" },
    { "Memory:", "mem_print_info" },
    { "Clocksource:", "clocksource" },
    { "Trying to unpack rootfs image as initramfs", "initramfs_unpack" },
    { "Run /init as init process", "run_init" },
    { "Kernel panic", "panic" },
};
#define NMILESTONES ((int)(sizeof(milestones) / sizeof(milestones[0])))
static bool milestone_hit[NMILESTONES];
static int milestone_highest = -1;

static void puthex(uint64_t v)
{
    char b[17];

    for (int i = 15; i >= 0; i--) {
        b[15 - i] = "0123456789abcdef"[(v >> (i * 4)) & 0xf];
    }
    b[16] = 0;
    latx_bare_uart_puts(b);
}

static void put_dec(uint64_t v)
{
    char b[24];
    int i = 23;

    b[i--] = 0;
    if (v == 0) {
        b[i--] = '0';
    }
    while (v != 0) {
        b[i--] = (char)('0' + (v % 10));
        v /= 10;
    }
    latx_bare_uart_puts(&b[i + 1]);
}

static bool log_contains(const uint8_t *log, uint32_t len, const char *needle)
{
    uint32_t n = 0;

    while (needle[n] != '\0') {
        n++;
    }
    if (n == 0 || len < n) {
        return false;
    }
    for (uint32_t i = 0; i + n <= len; i++) {
        uint32_t j = 0;

        while (j < n && log[i + j] == (uint8_t)needle[j]) {
            j++;
        }
        if (j == n) {
            return true;
        }
    }
    return false;
}

static void milestone_scan(void)
{
    for (int i = 0; i < NMILESTONES; i++) {
        if (milestone_hit[i]) {
            continue;
        }
        if (log_contains(g_log, g_log_len, milestones[i].marker)) {
            milestone_hit[i] = true;
            /* A panic is an event, not progress (LATR's same rule). */
            if (i != NMILESTONES - 1 && i > milestone_highest) {
                milestone_highest = i;
            }
            latx_bare_uart_puts("\nlata-linux: milestone ");
            latx_bare_uart_puts(milestones[i].name);
            latx_bare_uart_puts("\nlata-linux: milestone-level=");
            put_dec((uint64_t)i + 1);
            latx_bare_uart_puts("\n");
        }
    }
}

/* The machine's UART hook: mirror to the host console and keep the ring. */
static void linux_uart_out(void *opaque, uint8_t byte)
{
    (void)opaque;

    if (g_log_len < LOG_CAP) {
        g_log[g_log_len] = byte;
        __atomic_store_n(&g_log_len, g_log_len + 1, __ATOMIC_RELEASE);
    }
    if (byte == '\n') {
        milestone_scan();
    }
}

/* halt: the machine's exit request ends the loop.
 *
 * The dispatch layer hands every ops callback its `opaque`, which for this
 * install is the translate context, NOT the machine - casting it to
 * LataMachine* reads offsetof(exit_request) ~41 KB past the context, which
 * lands inside the code arena: the first emitted code bytes to reach that
 * offset flipped halt permanently and the boot spun 58M no-op dispatches at
 * one block boundary. Read the file-scope machine instead. */
static bool drv_halt(void *opaque)
{
    (void)opaque;
    return machine.exit_request != 0;
}

/* The guest's code-change epoch, served to the dispatcher's SMC query. */
static uint64_t drv_smc_epoch(void *opaque)
{
    (void)opaque;
    return lata_machine_smc_epoch();
}

/* bind: point the translate context at the hart that is about to run. */
static void drv_bind(void *opaque, CPUARMState *env)
{
    (void)opaque;

    drv_tctx.env = env;
    drv_tctx.cpu = &drv_cpu;
    drv_tctx.cpu->env_ptr = env;
    drv_tctx.tb = &drv_tb;
}

/* The real enter path, wrapped: enter the compiled block, then rescan the
 * console (a TB can write more bytes than the per-\n scan saw). */
static void drv_enter(void *opaque, uint64_t pc, void *code_addr)
{
    lata_enter_compiled_tb(opaque, pc, code_addr);
    milestone_scan();
}

/* No local lata_guest_ldl override: the linux image links the machine's
 * walking fetch hook (build/lata_mmu_linux_bare.o). An identity override here
 * read kernel VAs raw once the guest turned its MMU on, and the fetch faulted
 * with nowhere to go. */

void lata_fdt_trace(const char *msg)
{
    latx_bare_uart_puts("fdt:");
    latx_bare_uart_puts(msg);
    latx_bare_uart_puts("\n");
}

/* Host stable counter (LoongArch rdtime, 100 MHz under QEMU). The guest
 * timebase is 10 MHz, so one host tick is 1/10 of a guest tick: the divider
 * keeps the kernel's time from stalling (a busy udelay loop that reads a
 * frozen counter never converges). */
static uint64_t now_host_ticks(void)
{
    uint64_t v;

    __asm__ volatile("rdtime.d %0, $zero" : "=r"(v));
    return v;
}

/* The dispatcher's phase timers read the same counter (100 MHz). */
uint64_t lata_time_now(void)
{
    return now_host_ticks();
}

void kmain(void);
__asm__(".text\n.globl _start\n_start:\n"
        "  pcalau12i $sp, %pc_hi20(kstack)\n"
        "  addi.d $sp, $sp, %pc_lo12(kstack)\n"
        "  lu12i.w $t0, 512\n  add.d $sp, $sp, $t0\n"
        "  bl kmain\n"
        "1:\n  b 1b\n");
/* 2 MiB: the translator recurses further than 1 MiB allows (same as LATR). */
static uint8_t kstack[2u << 20] __attribute__((aligned(16), used));

/*
 * Fatal outer-fault reporter. The VMM runs with its own identity mapping and
 * no exception vector of its own, so any native memory fault inside generated
 * code (a lowering bug letting a guest VA reach a raw host access) is
 * unrecoverable. Without this handler the outer CPU takes the fault, finds
 * EENTRY = 0, and silently spins at PC 0 - which cost a whole debug round.
 * The stub reads ERA / BADV / ESTAT and parks after printing them.
 */
void lata_linux_exc_entry(void);
void lata_linux_exc_report(uint64_t era, uint64_t badv, uint64_t estat);
__asm__(".text\n.globl lata_linux_exc_entry\n"
        "lata_linux_exc_entry:\n"
        "  csrrd $a0, 0x6\n"   /* ERA   */
        "  csrrd $a1, 0x7\n"   /* BADV  */
        "  csrrd $a2, 0x5\n"   /* ESTAT */
        "  bl lata_linux_exc_report\n"
        "2:\n  b 2b\n");

void lata_linux_exc_report(uint64_t era, uint64_t badv, uint64_t estat)
{
    latx_bare_uart_puts("\nlata-linux: HOST FAULT era=");
    puthex(era);
    latx_bare_uart_puts(" badv=");
    puthex(badv);
    latx_bare_uart_puts(" estat=");
    puthex(estat);
    latx_bare_uart_puts("\n");
    /* Post-mortem straight from the dying process: dispatch counters, the
     * last entered TBs, and the arena bytes at the faulting PC. */
    {
        extern uint64_t lata_pc_trace[64];
        extern unsigned lata_pc_trace_idx;

        latx_bare_uart_puts(" pc_trace:");
        for (int i = 16; i > 0; i--) {
            unsigned idx = (unsigned)(lata_pc_trace_idx - (unsigned)i);

            latx_bare_uart_puts(" ");
            puthex(lata_pc_trace[idx & 63u]);
        }
        latx_bare_uart_puts("\n");
    }
    {
        const uint32_t *pc = (const uint32_t *)(uintptr_t)(era & ~3ull);

        latx_bare_uart_puts(" arena at era:");
        for (int i = -4; i < 4; i++) {
            latx_bare_uart_puts(" ");
            puthex(pc[i]);
        }
        latx_bare_uart_puts("\n");
    }
    latx_bare_uart_puts(" tbs=");
    put_dec(machine.cpu[0].tbs);
    latx_bare_uart_puts(" guest_pc=");
    puthex(machine.cpu[0].env.pc);
    latx_bare_uart_puts(" tr=");
    put_dec(machine.trap_count);
    latx_bare_uart_puts("\n");
    {
        /* The guest words at the faulting guest PC, read through the guest
         * MMU: which A64 instruction's lowering faulted on the host. */
        CPUARMState *ge = &machine.cpu[0].env;

        latx_bare_uart_puts(" guest insns at pc:");
        for (int i = -4; i < 8; i++) {
            uint64_t va = ge->pc + (uint64_t)i * 4u;
            uint64_t v = 0;

            if (lata_guest_mem_load(ge, va, 4, false, &v) == LATA_MEM_OK) {
                latx_bare_uart_puts(" ");
                puthex(v);
            } else {
                latx_bare_uart_puts(" -------");
            }
        }
        latx_bare_uart_puts("\n");
    }
    for (;;) {
    }
}

void kmain(void)
{
    const uint64_t image_len =
        (uint64_t)(uintptr_t)(lata_linux_image_end - lata_linux_image);
    const uint64_t initrd_len =
        (uint64_t)(uintptr_t)(lata_initrd_image_end - lata_initrd_image);
    uint64_t last_ticks;
    uint64_t last_reported = 0;
    int rc = 0;

#ifdef LATA_FORCE_NO_LBT
    /* Mainline QEMU advertises CPUCFG.2[22]=1 yet cannot decode the LBT-ARM
     * instructions the BT path emits (setarmj et al), so TB#0 dies with an
     * Instruction Non-Existent exception and no exception vector is installed.
     * Same switch as the ISA and SMP images: software NZCV unless the image was
     * built without the define. */
    {
        extern void lata_force_no_lbt(void);

        lata_force_no_lbt();
    }
#endif
    latx_bare_uart_puts("lata-linux: begin image=");
    put_dec(image_len);
    latx_bare_uart_puts(" initrd=");
    put_dec(initrd_len);
    latx_bare_uart_puts("\n");

    {
        extern bool lata_itemp_ring_on;

        lata_itemp_ring_on = true;
    }
    /* Install the fatal-fault reporter: EENTRY (CSR 0xc) with ECFG.VS = 0 so
     * every exception lands at the entry point itself. */
    __asm__ volatile("csrwr %0, 0xc" ::
                         "r"((uint64_t)(uintptr_t)lata_linux_exc_entry)
                     : "memory");
    {
        uint64_t ecfg;

        __asm__ volatile("csrrd %0, 0x4" : "=r"(ecfg));
        ecfg &= ~(7ull << 16); /* ECFG.VS = 0 */
        __asm__ volatile("csrwr %0, 0x4" :: "r"(ecfg) : "memory");
    }

    if (!lata_machine_init(&machine, machine_ram, GUEST_RAM_SIZE, 1,
                           machine_work, sizeof(machine_work))) {
        latx_bare_uart_puts("lata-linux: FAIL init\n");
        return;
    }
    machine.uart_out = linux_uart_out;
    machine.uart_out_opaque = NULL;
    latx_bare_uart_puts("lata-linux: load kernel\n");
    if (!lata_machine_load_kernel(&machine, lata_linux_image, image_len)) {
        latx_bare_uart_puts("lata-linux: FAIL load\n");
        return;
    }
    latx_bare_uart_puts("lata-linux: load initrd\n");
    if (!lata_machine_load_initrd(&machine, lata_initrd_image, initrd_len)) {
        latx_bare_uart_puts("lata-linux: FAIL initrd\n");
        return;
    }
    lata_machine_set_bootargs(
        &machine, "console=ttyAMA0 earlycon=pl011,mmio32,0x1c090000 "
                  "keep_bootcon panic=-1");
    if (!lata_machine_build_dtb(&machine)) {
        latx_bare_uart_puts("lata-linux: FAIL dtb\n");
        return;
    }
    if (!lata_machine_boot_kernel(&machine)) {
        latx_bare_uart_puts("lata-linux: FAIL boot_kernel\n");
        return;
    }
    latx_bare_uart_puts("lata-linux: entry=");
    puthex(machine.kernel_entry);
    latx_bare_uart_puts(" dtb=");
    puthex(machine.dtb_addr);
    latx_bare_uart_puts(" initrd=");
    puthex(machine.initrd_addr);
    latx_bare_uart_puts("\n");

    /* The translator's per-hart state, then the dispatcher install. The
     * kernel runs with its own MMU on, so the translating mem-ops must be
     * active before the first block. */
    lata_tr_data_init(&machine.cpu[0].env);
    machine.cpu[0].env.hartid = 0;
    drv_tctx.smc_epoch = drv_smc_epoch;
    drv_tctx.query_opaque = &machine;
    drv_ops = lata_translate_ops(&drv_tctx, drv_halt, NULL);
    machine.dispatch_bind = drv_bind;
    machine.bind_opaque = NULL;
    if (!lata_machine_install_dispatch(&machine, &drv_dispatch, drv_ops,
                                       &drv_tctx, drv_entries, drv_buckets,
                                       256, drv_arena, sizeof(drv_arena))) {
        latx_bare_uart_puts("lata-linux: FAIL dispatch install\n");
        return;
    }
    lata_machine_mmu_ops_enable(&machine);
    /* Isolation experiment (kept for the next root-cause pass): disabling
     * the direct-span fast path makes the boot die EARLIER (a pc=0 spiral
     * during head.S), so the checked-only path is not a fallback yet. The
     * linux-boot blocker is a direct-span delta applied at the wrong site
     * (the KASLR-shifted image mapping: t2 carried one site's delta,
     * 0x800000200000, into another site's native load). */
    {
#if 0
        extern void lata_mmu_direct_disable(void);

        lata_mmu_direct_disable();
#endif
    }
    /* FPE+SSE: the exit stub touches FCSR; EUEN is clear at reset. */
    {
        uint64_t euen = (1u << 0) | (1u << 1);

        __asm__ volatile("csrwr %0, 0x2" ::"r"(euen) : "memory");
    }
    /* The native<->BT switch stubs (guest x0 maps to host RA; see the SMP
     * image's note - a hand jirl would return through a clobbered RA). */
    {
        static uint8_t stub_code[8192] __attribute__((aligned(4096)));

        tcg_ctx->code_ptr = stub_code;
        (void)lata_gen_prologue(tcg_ctx);
        tcg_ctx->code_ptr = stub_code + 4096;
        (void)lata_gen_epilogue(tcg_ctx);
    }

    latx_bare_uart_puts("lata-linux: run\n");
    last_ticks = now_host_ticks();
    while (machine.exit_request == 0) {
        uint64_t before = machine.cpu[0].tbs;
        uint64_t now;

        rc = lata_machine_run(&machine, PROGRESS_EVERY);
        /* Advance the guest clock from the host counter. */
        now = now_host_ticks();
        if (now != last_ticks) {
            lata_machine_tick(&machine, (now - last_ticks) / 10u);
            last_ticks = now;
        }
        milestone_scan();
        if (machine.cpu[0].tbs != last_reported) {
            extern uint64_t lata_time_translate;
            extern uint64_t lata_time_enter;
            static uint64_t last_tr, last_en, last_ticks_report;

            latx_bare_uart_puts("lata-linux: tbs=");
            put_dec(machine.cpu[0].tbs);
            latx_bare_uart_puts(" pc=");
            puthex(machine.cpu[0].env.pc);
            latx_bare_uart_puts(" log=");
            put_dec(g_log_len);
            latx_bare_uart_puts(" uart=");
            put_dec(machine.uart_bytes);
            latx_bare_uart_puts(" esr=");
            puthex(machine.cpu[0].env.esr_el1);
            latx_bare_uart_puts(" far=");
            puthex(machine.cpu[0].env.sve_ctrl.last_fault_va);
            latx_bare_uart_puts(" elr=");
            puthex(machine.cpu[0].env.elr_el1);
            /* Phase split since the last line: translate vs execute, in
             * host ms (100 MHz), plus the machine-tick share. */
            latx_bare_uart_puts(" tr_ms=");
            put_dec((lata_time_translate - last_tr) / 100000u);
            latx_bare_uart_puts(" en_ms=");
            put_dec((lata_time_enter - last_en) / 100000u);
            if (last_ticks_report != 0) {
                latx_bare_uart_puts(" tick_ms=");
                put_dec((now - last_ticks_report) / 100000u);
            }
            last_tr = lata_time_translate;
            last_en = lata_time_enter;
            last_ticks_report = now;
            last_reported = machine.cpu[0].tbs;
            latx_bare_uart_puts("\n");
        }
        if (rc == 3) {
            latx_bare_uart_puts("lata-linux: cpu left the machine\n");
            break;
        }
        if (rc == 1) {
            break; /* the machine stopped (exit request) */
        }
        static int idle_rounds;
        static uint64_t stall_pc;

        if (machine.cpu[0].tbs == before) {
            /* Every hart yielded: WFI waiting or parked. The tick above
             * may have have created a wake source. */
            idle_rounds++;
            if (idle_rounds == 1 || idle_rounds % 64 == 0) {
                latx_bare_uart_puts("lata-linux: idle pc=");
                puthex(machine.cpu[0].env.pc);
                latx_bare_uart_puts(" wfi=");
                put_dec(machine.cpu[0].wfi);
                latx_bare_uart_puts(" log=");
                put_dec(g_log_len);
                latx_bare_uart_puts("\n");
            }
        } else {
            idle_rounds = 0;
        }
        /* The wedge this boot actually hits: tbs advances forever but the
         * guest PC never moves - a hot loop round-tripping the dispatcher.
         * Detect it by the unchanged guest PC, then dump the full state.
         * A genuinely long loop (a multi-megabyte DC ZVA memset spans
         * several batches) also ends every batch on the same PC, so the
         * register fingerprint must freeze too before this is a wedge. */
        {
            static uint64_t stall_pc;
            static int stall_rounds;
            static uint64_t fp_prev, fp_cur;

            fp_cur = machine.cpu[0].env.xregs[0] ^
                     (machine.cpu[0].env.xregs[2] << 17) ^
                     (machine.cpu[0].env.xregs[8] << 1) ^
                     (machine.cpu[0].env.xregs[29] << 3) ^
                     (machine.cpu[0].env.xregs[30] << 5) ^
                     (machine.cpu[0].env.xregs[31] << 7) ^
                     (machine.cpu[0].env.esr_el1 << 11) ^
                     (machine.cpu[0].env.sve_ctrl.last_fault_va << 13);

            if (machine.cpu[0].env.pc == stall_pc && fp_cur == fp_prev) {
                stall_rounds++;
                if (stall_rounds > 0 && stall_rounds < 8) {
                    /* Watch the loop-carried registers across batches. */
                    latx_bare_uart_puts("lata-linux: stall watch r=");
                    put_dec(stall_rounds);
                    latx_bare_uart_puts(" x2=");
                    puthex(machine.cpu[0].env.xregs[2]);
                    latx_bare_uart_puts(" x8=");
                    puthex(machine.cpu[0].env.xregs[8]);
                    latx_bare_uart_puts("\n");
                }
            } else {
                stall_pc = machine.cpu[0].env.pc;
                stall_rounds = 0;
            }
            fp_prev = fp_cur;
            if (stall_rounds == 8) {
                CPUARMState *e = &machine.cpu[0].env;
                static const char *names[8] = { "x0", "x1", "x2", "x3",
                                                "x4", "x5", "x29", "x30" };
                unsigned idx[8] = { 0, 1, 2, 3, 4, 5, 29, 30 };

                latx_bare_uart_puts("lata-linux: STALL state pc=");
                puthex(e->pc);
                latx_bare_uart_puts("\n");
                /* The guest-PC ring: how the boot walked into the stall.
                 * The same trace the host-fault post-mortem prints. */
                {
                    extern uint64_t lata_pc_trace[64];
                    extern unsigned lata_pc_trace_idx;

                    latx_bare_uart_puts("  pc_trace:");
                    for (int i = 32; i > 0; i--) {
                        unsigned tidx =
                            (unsigned)(lata_pc_trace_idx - (unsigned)i);

                        latx_bare_uart_puts(" ");
                        puthex(lata_pc_trace[tidx & 63u]);
                    }
                    latx_bare_uart_puts("\n");
                }
                for (unsigned i = 0; i < 8; i++) {
                    latx_bare_uart_puts("  ");
                    latx_bare_uart_puts(names[i]);
                    latx_bare_uart_puts("=");
                    puthex(e->xregs[idx[i]]);
                    latx_bare_uart_puts("\n");
                }
                latx_bare_uart_puts("  sp=");
                puthex(e->xregs[31]);
                latx_bare_uart_puts("\n  pstate=");
                puthex(e->pstate);
                latx_bare_uart_puts("\n  sctlr=");
                puthex(e->sctlr_el1);
                latx_bare_uart_puts("\n  vbar=");
                puthex(e->vbar_el1);
                latx_bare_uart_puts("\n  elr=");
                puthex(e->elr_el1);
                latx_bare_uart_puts("\n  spsr=");
                puthex(e->spsr_el1);
                latx_bare_uart_puts("\n  esr=");
                puthex(e->esr_el1);
                latx_bare_uart_puts("\n  tcr=");
                puthex(e->tcr_el1);
                latx_bare_uart_puts("\n  ttbr0=");
                puthex(e->ttbr0_el1);
                latx_bare_uart_puts("\n  ttbr1=");
                puthex(e->ttbr1_el1);
                latx_bare_uart_puts("\n  trap_count=");
                puthex(machine.trap_count);
                latx_bare_uart_puts("\n  hart.wfi=");
                puthex(machine.cpu[0].wfi);
                latx_bare_uart_puts("\n  hart.park.command=");
                puthex(machine.cpu[0].park.command);
                latx_bare_uart_puts("\n  hart.park.wake=");
                puthex(machine.cpu[0].park.wake);
                latx_bare_uart_puts("\n  gic.pending=");
                puthex(lata_gic_has_pending(&machine.sys.gic, 0) ? 1 : 0);
                if (machine.dispatch != NULL) {
                    LataDispatch *dd = machine.dispatch;

                    latx_bare_uart_puts("\n  dispatch.translated=");
                    puthex(dd->translated);
                    latx_bare_uart_puts("\n  dispatch.executed=");
                    puthex(dd->executed);
                    latx_bare_uart_puts("\n  dispatch.cache_hits=");
                    puthex(dd->cache_hits);
                    latx_bare_uart_puts("\n  dispatch.refused=");
                    puthex(dd->refused);
                    latx_bare_uart_puts("\n  dispatch.reclaims=");
                    puthex(dd->reclaims);
                    latx_bare_uart_puts("\n  dispatch.smc_flushes=");
                    puthex(dd->smc_flushes);
                    latx_bare_uart_puts("\n  dispatch.arena_used=");
                    puthex(dd->arena_used);
                }
                {
                    /* The last 64 TB entries: the wedge loop's shape, plus
                     * the guest x0 at each entry (does a register update
                     * inside the loop survive the exit?). */
                    extern uint64_t lata_pc_trace[64];
                    extern uint64_t lata_x0_trace[64];
                    extern unsigned lata_pc_trace_idx;

                    unsigned start = lata_pc_trace_idx & 63u;
                    latx_bare_uart_puts("\n  pc_trace:");
                    for (unsigned i = 0; i < 64; i++) {
                        if ((i & 3u) == 0) {
                            latx_bare_uart_puts("\n   ");
                        }
                        latx_bare_uart_puts(" [");
                        puthex(lata_pc_trace[(start + i) & 63u]);
                        latx_bare_uart_puts(",");
                        puthex(lata_x0_trace[(start + i) & 63u]);
                        latx_bare_uart_puts("]");
                    }
                    latx_bare_uart_puts("\n");
                }
                {
                    /* Ground truth for the wedge: the guest words at the
                     * stalled PC, read through the guest MMU. */
                    CPUARMState *ge = &machine.cpu[0].env;

                    latx_bare_uart_puts("\n  insns at pc:");
                    for (int i = -4; i < 8; i++) {
                        uint64_t va = ge->pc + (uint64_t)i * 4u;
                        uint64_t v = 0;

                        if (lata_guest_mem_load(ge, va, 4, false, &v) ==
                            LATA_MEM_OK) {
                            latx_bare_uart_puts(" ");
                            puthex(v);
                        } else {
                            latx_bare_uart_puts(" -------");
                        }
                    }
                    latx_bare_uart_puts("\n");
                }
                if (machine.dispatch != NULL) {
                    /* The native words of the cached TB at the stall PC:
                     * what the guest instruction actually lowered to. */
                    LataDispatch *dd = machine.dispatch;
                    const uint32_t *code = NULL;
                    uint32_t code_size = 0;

                    for (uint32_t i = 0; i < dd->cache.capacity; i++) {
                        const TbCacheEntry *en = &dd->cache.entries[i];

                        if (en->used && en->pc == machine.cpu[0].env.pc) {
                            code = (const uint32_t *)(uintptr_t)en->code;
                            code_size = en->code_size;
                            latx_bare_uart_puts("\n  tb code_size=");
                            puthex(code_size);
                            break;
                        }
                    }
                    if (code != NULL) {
                        unsigned n = code_size / 4u;

                        latx_bare_uart_puts("\n  tb native:");
                        for (unsigned j = 0; j < n; j++) {
                            if ((j & 7u) == 0) {
                                latx_bare_uart_puts("\n   ");
                            }
                            latx_bare_uart_puts(" ");
                            puthex(code[j]);
                        }
                        latx_bare_uart_puts("\n");
                    }
                }
                latx_bare_uart_puts("\n");
                /* Park instead of exiting: the frozen guest state stays
                 * readable through the outer QEMU's gdbstub (the wedge
                 * post-mortem needs the TB cache and the arena). */
                latx_bare_uart_puts("lata-linux: parked on STALL\n");
                for (;;) {
                    __asm__ volatile("" ::: "memory");
                }
            }
        }
        if (milestone_hit[NMILESTONES - 2]) {
            /* "Run /init" reached: the boot is done - the harness reports
             * and stops before userspace runs unbounded. */
            break;
        }
#if STEP_BUDGET != 0
        if (machine.cpu[0].tbs >= STEP_BUDGET) {
            latx_bare_uart_puts("lata-linux: step budget reached\n");
            break;
        }
#endif
    }

    milestone_scan();
    latx_bare_uart_puts("\nlata-linux: milestones reached:");
    for (int i = 0; i < NMILESTONES; i++) {
        if (milestone_hit[i]) {
            latx_bare_uart_puts(" ");
            latx_bare_uart_puts(milestones[i].name);
        }
    }
    latx_bare_uart_puts("\nlata-linux: milestone-highest=");
    if (milestone_highest < 0) {
        latx_bare_uart_puts("none");
    } else {
        latx_bare_uart_puts(milestones[milestone_highest].name);
    }
    latx_bare_uart_puts("\nlata-linux: milestone-level=");
    put_dec((uint64_t)(milestone_highest + 1));
    latx_bare_uart_puts("\nlata-linux: tbs=");
    put_dec(machine.cpu[0].tbs);
    latx_bare_uart_puts(" final-pc=");
    puthex(machine.cpu[0].env.pc);
    latx_bare_uart_puts(" uart-bytes=");
    put_dec(machine.uart_bytes);
    latx_bare_uart_puts(" irq-taken=");
    put_dec(machine.cpu[0].irq_taken);
    latx_bare_uart_puts("\nlata-linux: done\n");
}
