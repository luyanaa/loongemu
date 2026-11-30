/*
 * Bare-metal LoongArch driver for the LATA two-vCPU SMP bring-up image.
 *
 * The machine under test is the real one (LataMachine): two vCPUs, the GIC,
 * the generic timer, the DTB and the exit device, with generated AArch64 code
 * executed through the real enter_tb trampoline. The guest
 * (baremetal/bare/lata_smp_guest.S) is loaded as firmware at the machine's
 * RAM base.
 *
 * Flow:
 *   1. machine_init(2 CPUs) -- only the boot CPU online;
 *   2. cpu_on(1, secondary_entry) -- the release word publishes the entry,
 *      CPU 1 comes online and dispatches from secondary_entry;
 *   3. the guest's hart 0 counts 8 AMOs and waits for hart 1's done flag;
 *      hart 1 counts 4 and publishes h1_done;
 *   4. both done: the boot CPU writes the machine's exit device with
 *      0x5555, which the driver reads back from the machine.
 */
#include <string.h>

#include "exec/exec-all.h"
#include "tcg/tcg.h"
#include "loongemu/lata-machine.h"
#include "lata-dispatch.h"

/* The real translator pipeline, linked from the LATA core. */
extern void lata_tr_data_init(void *env);
extern int tr_ir2_assemble(const void *code_start_addr);
extern bool tr_ir2_generate(TranslationBlock *tb);
extern void tr_init(void *tb);
extern void tr_fini(void);
extern void target_disasm(TranslationBlock *tb, int *max_insns, CPUState *cpu);
extern uint64_t context_switch_native_to_bt;
extern uint64_t context_switch_native_to_bt_ret_0;
extern uint64_t context_switch_bt_to_native;
/* The LATA core's stub generators: prologue = native->BT enter stub (saves
 * the native callee-saved frame, loads the guest GPRs from env, jumps into
 * the block), epilogue = BT->native exit stub (the generated code's exit
 * branch target: spills the guest GPRs back to env, restores the native
 * frame, returns). The hand trampolines cannot replace these: guest x0 is
 * mapped to host r1 (RA) by arm_la_map, so the exit path must spill and
 * restore around it, not just jirl through a clobbered RA. */
extern int lata_gen_prologue(void *tcg_ctx);
extern int lata_gen_epilogue(void *tcg_ctx);

/* The code buffer each hart's translated block lands in, and the IR2 word
 * array the translator fills. */
static uint8_t code_bufs[2][1u << 16] __attribute__((aligned(4096)));
uint64_t latx_tcg_gen_insn_data[TCG_MAX_INSNS * 2];
static TranslationBlock tbs[2];
static CPUARMState envs[2];
static CPUState cpus[2];
static uint64_t tb_pcs[2];

void lata_enter_tb(void *envp, void *code);
void *stderr;

/* The guest's shared page (see lata_smp_guest.S): the driver and the guest
 * agree on the layout. The guest builds its SHARE literal as RAM base +
 * 0x1000 (movz/movk), so the driver polls the same page one page above the
 * RAM base. */
#define SHARE (LATA_MACHINE_RAM_BASE + UINT64_C(0x1000))
#define SHARE_H0_COUNT (SHARE + 0x00)
#define SHARE_H1_COUNT (SHARE + 0x04)
#define SHARE_H0_DONE (SHARE + 0x18)
#define SHARE_H1_DONE (SHARE + 0x20)
#define SHARE_EXIT (SHARE + 0x28)

static LataDispatch drv_dispatch;
static LataTranslateCtx drv_tctx;
static TbCacheEntry drv_entries[64];
static uint32_t drv_buckets[64];
static uint8_t drv_arena[256u * 1024u]
    __attribute__((aligned(4096)));
static const LataDispatchOps *drv_ops;

/* Set once the machine is built (line ~290); read by drv_halt below. */
static LataMachine *g_machine;

/* halt: the machine's exit request ends the loop.
 *
 * The dispatch layer hands every ops callback its `opaque`, which for this
 * install is the translate context, NOT the machine - casting it to
 * LataMachine* reads offsetof(exit_request) far past the context (inside the
 * code arena). Read the recorded machine pointer instead. */
static bool drv_halt(void *opaque)
{
    (void)opaque;
    return g_machine != NULL && g_machine->exit_request != 0;
}

/* The guest's code-change epoch, served to the dispatcher's SMC query: the
 * machine's IC IVAU/IALLU hook bumps it, the next dispatch drops its
 * caches. */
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
    drv_tctx.cpu = &cpus[env != NULL ? (unsigned)env->hartid : 0];
    drv_tctx.cpu->env_ptr = env;
    drv_tctx.tb = &tbs[env != NULL ? (unsigned)env->hartid : 0];
}

/* The guest publishes 32-bit words; a 64-bit read spans two of them, so the
 * checks mask to the word they name. */
static uint32_t rd32(uint64_t pa);

/*
 * The real enter_tb: translate the guest PC this hart is at (the LATA
 * pipeline, one TB at a time) and enter the generated code. The TB returns
 * to the driver at its exit branch, so the machine's dispatcher sees one
 * round-trip per TB -- the same shape the ISA smoke image uses.
 */
static void lata_smp_enter_tb(void *envp, void *code)
{
    CPUARMState *env = (CPUARMState *)envp;
    unsigned hart = (unsigned)env->hartid;
    int max_insns = 3;

    (void)code;
    /* tr_data is a global pointer: rebind it to THIS hart's env on every
     * dispatch, or the translator reads and writes the wrong hart's state. */
    lata_tr_data_init(env);
    memset(&tbs[hart], 0, sizeof(tbs[hart]));
    tbs[hart].pc = env->pc;
    tbs[hart].tc.ptr = code_bufs[hart];
    tbs[hart].cflags = 0;
    cpus[hart].env_ptr = env;
    tcg_ctx->gen_insn_data = latx_tcg_gen_insn_data;
    target_disasm(&tbs[hart], &max_insns, &cpus[hart]);
    tr_init(&tbs[hart]);
    tr_ir2_generate(&tbs[hart]);
    tr_ir2_assemble(code_bufs[hart]);
    tr_fini();
    __asm__ volatile("ibar 0" ::: "memory");
    /* Enter the block through the generated native->BT stub: it saves the
     * native frame, loads the guest GPRs from env and jumps into the block;
     * the block's exit branch lands in the generated BT->native stub, which
     * spills the guest GPRs to env and returns here. */
    ((void (*)(void *, void *))(uintptr_t)context_switch_bt_to_native)(
        envp, code_bufs[hart]);
}

/* enter: the adapter's compiled-TB entry, wrapped with the exit-marker
 * routing. Translated stores are identity-mapped, so the guest's marker
 * store lands in the shared page, not in the machine model; the driver
 * routes the machine's exit request on its behalf at the TB boundary. */
static void drv_enter(void *opaque, uint64_t pc, void *code_addr)
{
    lata_enter_compiled_tb(opaque, pc, code_addr);
    if (g_machine != NULL && g_machine->exit_request == 0 &&
        rd32(SHARE_EXIT) == 0x5555) {
        lata_machine_mmio_write(g_machine, 0, LATA_MACHINE_EXIT_BASE, 4,
                                0x5555);
    }
}

/* The FDT writer's trace hook, wired to the UART. */
void lata_fdt_trace(const char *msg)
{
    latx_bare_uart_puts("fdt:");
    latx_bare_uart_puts(msg);
    latx_bare_uart_puts("\n");
}

/* Strong override of the weak guest-fetch hook: identity-mapped code. */
uint32_t lata_guest_ldl(uint64_t addr)
{
    return *(const uint32_t *)(uintptr_t)addr;
}

/* The bare image's UART is wired by hand (printf is not; the ISA image uses
 * the same pair). */
#define UART0_THR ((volatile unsigned char *)0x1fe001e0)
void latx_bare_uart_putc(int c) { *UART0_THR = (unsigned char)c; }
void latx_bare_uart_puts(const char *s) { while (*s) { latx_bare_uart_putc(*s++); } }

static void puthex(uint64_t v)
{
    char b[17];
    for (int i = 15; i >= 0; i--) {
        b[15 - i] = "0123456789abcdef"[(v >> (i * 4)) & 0xf];
    }
    b[16] = 0;
    latx_bare_uart_puts(b);
}

static void uart_putdec(uint64_t v)
{
    char b[24];
    int i = 23;

    b[i--] = 0;
    if (v == 0) { b[i--] = '0'; }
    while (v != 0) { b[i--] = (char)('0' + (v % 10)); v /= 10; }
    latx_bare_uart_puts(&b[i + 1]);
}

extern const uint8_t lata_smp_guest[];
extern const uint8_t lata_smp_guest_end[];

static int checks;
static int failures;

#define CHECK(cond, name)                                                   \
    do {                                                                    \
        checks++;                                                           \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            latx_bare_uart_puts("lata-smp: FAIL ");                         \
            latx_bare_uart_puts(name);                                      \
            latx_bare_uart_puts("\n");                                      \
        }                                                                   \
    } while (0)

static uint32_t rd32(uint64_t pa)
{
    uint32_t v = 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)pa;

    for (int i = 3; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

static uint64_t rd64(uint64_t pa)
{
    uint64_t v = 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)pa;

    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

static void wr32(uint64_t pa, uint32_t v)
{
    uint8_t *p = (uint8_t *)(uintptr_t)pa;

    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Freestanding entry: set up a stack, run main, spin when it returns (the
 * run script's watchdog ends the QEMU process at the done token). */
int kmain(void);
__asm__(".text\n.globl _start\n_start:\n"
        "  pcalau12i $sp, %pc_hi20(kstack)\n"
        "  addi.d $sp, $sp, %pc_lo12(kstack)\n"
        "  lu12i.w $t0, 16\n"
        "  add.d $sp, $sp, $t0\n"
        "  bl kmain\n"
        "1:\n  b 1b\n");
static char kstack[65536] __attribute__((aligned(16), used));

static uint8_t machine_ram[16u << 20]
    __attribute__((section(".machine_ram"), aligned(4096)));

/* The multi-TB dispatcher's state, ops and storage: the arena holds the
 * emitted host code, the cache keys it by (pc, as, el). */
int kmain(void)
{
    LataMachine m;
    uint8_t *ram = machine_ram;
    const uint64_t guest_len =
        (uint64_t)(uintptr_t)(lata_smp_guest_end - lata_smp_guest);

#ifdef LATA_FORCE_NO_LBT
    /* Debug image: run the software NZCV path on a host that has LBT (same
     * switch as the ISA image). mainline QEMU advertises CPUCFG.2[22]=1 yet
     * cannot decode LBT, so this is also what makes the image runnable on
     * stock qemu-system-loongarch64. */
    {
        extern void lata_force_no_lbt(void);

        lata_force_no_lbt();
    }
#endif
    g_machine = &m;
    latx_bare_uart_puts("lata-smp: start\n");
    latx_bare_uart_puts("lata-smp: step init\n");

    if (!lata_machine_init(&m, ram, sizeof(machine_ram), 2, NULL, 0)) {
        latx_bare_uart_puts("lata-smp: FAIL machine init\n");
        return 1;
    }
    latx_bare_uart_puts("lata-smp: step fw\n");
    if (!lata_machine_load_firmware(&m, lata_smp_guest, guest_len)) {
        latx_bare_uart_puts("lata-smp: FAIL firmware load\n");
        return 1;
    }
    latx_bare_uart_puts("lata-smp: step dtb ram=");
    puthex((uint64_t)(uintptr_t)machine_ram);
    latx_bare_uart_puts("\n");
    if (!lata_machine_build_dtb(&m)) {
        latx_bare_uart_puts("lata-smp: FAIL dtb build\n");
        return 1;
    }
    latx_bare_uart_puts("lata-smp: step boot\n");
    if (!lata_machine_boot(&m)) {
        latx_bare_uart_puts("lata-smp: FAIL boot\n");
        return 1;
    }
    /* The secondary is released through the machine's spin-table: the
     * release word the DTB names is the one cpu_on writes. */
    latx_bare_uart_puts("lata-smp: step cpu_on\n");
    if (!lata_machine_cpu_on(&m, 1, LATA_MACHINE_FIRMWARE_BASE + 0x40u)) {
        latx_bare_uart_puts("lata-smp: FAIL cpu_on\n");
        return 1;
    }

    latx_bare_uart_puts("lata-smp: step enter_tb\n");
    /* Per-hart translator state first: the stub generators below run the
     * translator's assembler, so a bound tr_data must exist. */
    for (unsigned i = 0; i < 2; i++) {
        lata_tr_data_init(&envs[i]);
        envs[i].hartid = i;
    }
    /* Build the ops table for the installed dispatcher: translate = the real
     * pipeline (target_disasm -> ... -> bounded assemble), enter = the
     * generated stubs, halt = the machine's exit request. */
    drv_tctx.smc_epoch = drv_smc_epoch;
    drv_tctx.query_opaque = &m;
    drv_ops = lata_translate_ops(&drv_tctx, drv_halt, NULL);
    /* Wrap the adapter's enter with the exit-marker routing: the driver
     * polls the shared page after every TB and routes the machine's exit
     * request when the guest stores the marker. */
    {
        LataDispatchOps *o = (LataDispatchOps *)drv_ops;

        o->enter = drv_enter;
    }
    m.dispatch_bind = drv_bind;
    m.bind_opaque = NULL;
    /* Install the multi-TB dispatcher: dispatch_once() now serves cached
     * host code from the arena instead of re-translating per dispatch.
     * The ctx's env is rebound to the running hart by dispatch_bind. */
    {
        if (!lata_machine_install_dispatch(&m, &drv_dispatch, drv_ops,
                                           &drv_tctx, drv_entries, drv_buckets,
                                           64, drv_arena,
                                           sizeof(drv_arena))) {
            latx_bare_uart_puts("lata-smp: FAIL dispatch install\n");
            return 1;
        }
    }
    /* Enable FPE+SSE (the exit stub reads/writes FCSR; the FP unit must be
     * on in the bare image, EUEN is clear at reset). */
    {
        uint64_t euen = (1u << 0) | (1u << 1);
        __asm__ volatile("csrwr %0, 0x2" :: "r"(euen) : "memory");
    }
    /* Generate the real native<->BT switch stubs into scratch code buffers:
     * the prologue (context_switch_bt_to_native) saves the native frame and
     * loads the guest GPRs from env; the epilogue (the generated code's exit
     * branch target) spills the guest GPRs back to env and restores the
     * native frame. Guest x0 lives in host r1 = RA, so a hand jirl through
     * RA would return through a clobbered register. */
    {
        static uint8_t prologue_code[4096] __attribute__((aligned(4096)));
        tcg_ctx->code_ptr = prologue_code;
        int n = lata_gen_prologue(tcg_ctx);
        latx_bare_uart_puts("lata-smp: prologue words=");
        puthex((uint64_t)(n > 0 ? n : 0));
        latx_bare_uart_puts("\n");
    }
    {
        static uint8_t epilogue_code[4096] __attribute__((aligned(4096)));
        tcg_ctx->code_ptr = epilogue_code;
        int n = lata_gen_epilogue(tcg_ctx);
        latx_bare_uart_puts("lata-smp: epilogue words=");
        puthex((uint64_t)(n > 0 ? n : 0));
        latx_bare_uart_puts("\n");
    }
    latx_bare_uart_puts("lata-smp: step run\n");
    /* The guest runs both harts; the exit marker lands in the shared page. */
    {
        int rc = lata_machine_run(&m, 4096);

        latx_bare_uart_puts("lata-smp: run rc=");
        uart_putdec((uint64_t)(rc < 0 ? 0 : rc));
        latx_bare_uart_puts("\n");
        CHECK(rc == 1, "the machine stops on the guest's exit request");
    }

    latx_bare_uart_puts("lata-smp: step checks\n");
    CHECK(rd32(SHARE_H0_COUNT) == 8, "hart 0 counted 8 AMOs");
    CHECK(rd32(SHARE_H1_COUNT) == 4, "hart 1 counted 4 increments");
    CHECK(rd32(SHARE_H0_DONE) == 1, "hart 0 done");
    CHECK(rd32(SHARE_H1_DONE) == 1, "hart 1 done");
    CHECK(rd32(SHARE_EXIT) == 0x5555, "the exit marker reached the shared page");
    /* The exit device is a machine-routed MMIO word: go through the model,
     * a raw store would bypass the routing the guest's stores take. */
    lata_machine_mmio_write(&m, 0, LATA_MACHINE_EXIT_BASE, 4, 0x5555);
    CHECK(m.exit_request == 0x5555, "the machine exit device takes the code");

    latx_bare_uart_puts("lata-smp: checks ");
    uart_putdec((uint64_t)checks);
    latx_bare_uart_puts(" failures ");
    uart_putdec((uint64_t)failures);
    latx_bare_uart_puts("\n");
    latx_bare_uart_puts(failures == 0 ? "lata-smp: PASS\n" : "lata-smp: FAIL\n");
    /* The run script's done token: it must appear in the serial log before
     * the exit device stops the machine, or the script reports a premature
     * QEMU exit even on a green run. */
    latx_bare_uart_puts("lata-smp: done\n");
    return failures == 0 ? 0 : 1;
}
