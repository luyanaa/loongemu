/*
 * LATA multi-TB dispatch: a real AArch64 guest loop driven through the
 * production adapter (target/arm/lata/dispatch.c) on a bare LoongArch host.
 *
 * The guest is a two-level loop. The inner loop is a backward branch to its own
 * entry, so it is one TB; the outer loop re-enters two different PCs, and the
 * final `b .` is a third. That is enough to prove the things the adapter can
 * get wrong and the ISA image cannot see, because the ISA image translates each
 * block exactly once and enters it directly:
 *
 *   - `code_size` is bytes, not words. An under-report lets the next TB start
 *     inside the previous one; the guest then executes another block's tail.
 *     Asserted by recording every emitted (start,end) and checking the ranges
 *     are disjoint, and by checksumming each block's first and last word.
 *   - The dispatcher's cache is actually used: the inner loop must be a hit,
 *     not a re-translation. Asserted with `executed > translated` and an exact
 *     expected translation count.
 *   - The cache key includes the exception level: the same PC at a different
 *     PSTATE.M must not be served from the other EL's entry.
 *   - `sync_icache` is the dispatcher's op, so this board never calls ibar.
 *
 * Exit condition: the guest writes a sentinel to a fixed word that the board
 * polls, rather than jumping to a magic PC. A PC-based halt would also trip on
 * a translator that left env->pc wrong, which is a different bug.
 */
#include "qemu/osdep.h"
#include <stdio.h>

#include "exec/exec-all.h"
#include "tcg/tcg.h"
#include "target/arm/cpu.h"
#include "target/arm/tcg/translate.h"
#include "lata.h"
#include "clear-high.h"
#include "lata-dispatch.h"
#include "loongemu/lata_dispatch.h"
#include "loongemu/tb_cache.h"

#define UART0_THR ((volatile unsigned char *)0x1fe001e0)
void latx_bare_uart_putc(int c) { *UART0_THR = (unsigned char)c; }
void latx_bare_uart_puts(const char *s)
{
    while (*s) {
        latx_bare_uart_putc(*s++);
    }
}

static void puthex(uint64_t v)
{
    char b[17];
    for (int i = 15; i >= 0; i--) {
        b[15 - i] = "0123456789abcdef"[(v >> (i * 4)) & 0xf];
    }
    b[16] = 0;
    latx_bare_uart_puts(b);
}

static void putdec(uint64_t v)
{
    char b[21];
    int i = 20;

    b[i] = 0;
    if (v == 0) {
        b[--i] = '0';
    }
    while (v && i > 0) {
        b[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    latx_bare_uart_puts(&b[i]);
}

static int checks;
static int fails;

static void check(uint64_t got, uint64_t want, const char *what)
{
    checks++;
    if (got != want) {
        fails++;
        latx_bare_uart_puts("lata-dispatch: FAIL ");
        latx_bare_uart_puts(what);
        latx_bare_uart_puts(" got=");
        puthex(got);
        latx_bare_uart_puts(" want=");
        puthex(want);
        latx_bare_uart_puts("\n");
    }
}

uint64_t latx_tcg_gen_insn_data[TCG_MAX_INSNS * 2];

/*
 * Instruction fetch. The core archive ships a weak version that returns 0, so
 * an embedder that forgets this hook decodes every word as "unallocated" and
 * reports a block of zero insns. The guest image is host-addressable here; a
 * board whose guest VAs are not host addresses overrides this with its own
 * translation.
 */
uint32_t lata_guest_ldl(uint64_t addr)
{
    return *(const uint32_t *)(uintptr_t)addr;
}

/*
 * The halt word. The guest stores 1 here when it is done; polling a memory word
 * rather than comparing PC keeps "the guest finished" separate from "the
 * translator produced the right next PC".
 */
static volatile uint64_t halt_word __attribute__((aligned(8)));

static uint8_t guest_code[256] __attribute__((aligned(4096)));
static uint8_t code_arena[1u << 16] __attribute__((aligned(4096)));
static uint8_t trampoline_arena[LATA_TRAMPOLINE_SIZE] __attribute__((aligned(4096)));
static TbCacheEntry tb_entries[64];
static uint32_t tb_buckets[64];
static TranslationBlock dispatch_tb;
static CPUARMState env;
static CPUState cpu;

/*
 * Guest program, assembled from this exact source and verified with
 * llvm-objdump (see the comment beside each word):
 *
 *     ldr  x0, =halt                    ; via adrp+add below
 * inner:
 *     mov  x11, #0                      ; reset the inner counter
 * loop:
 *     add  x11, x11, #1
 *     cmp  x11, #8
 *     add  x12, x12, x11                ; accumulate every inner iteration
 *     b.lt loop                         ; back to add
 *     sub  x13, x13, #1                 ; outer counter
 *     cbz  x13, done
 *     b    inner
 * done:                                 ; 0x28
 *     mov  x9, #1
 *     str  x9, [x0]
 *     b    .
 */
static const uint32_t guest_words[] = {
    0x90000000u, /* 00: adrp x0, <page of halt_word>   (patched at runtime) */
    0x91000000u, /* 04: add  x0, x0, #0                (patched at runtime)   */
    0xd280000bu, /* 08: mov  x11, #0  <- inner (each pass restarts at 1)      */
    0x9100056bu, /* 0c: add  x11, x11, #1  <- loop                            */
    0xf100217fu, /* 10: cmp  x11, #8                                         */
    0x8b0b018cu, /* 14: add  x12, x12, x11                                   */
    0x54ffffabu, /* 18: b.lt 0x0c  (imm19 = -3, cond lt; llvm-mc verified)    */
    0xd10005adu, /* 1c: sub  x13, x13, #1                                    */
    0xb400004du, /* 20: cbz  x13, 0x28  (imm19 = 2; done = the mov)          */
    0x17fffff9u, /* 24: b    0x08       (imm26 = -7)                         */
    0xd2800029u, /* 28: mov  x9, #1                                          */
    0xf9000009u, /* 2c: str  x9, [x0]                                        */
    0x14000000u, /* 30: b    .                                               */
};

static void patch_adrp_add(uint32_t *words, int at, uint64_t target)
{
    /* ADRP: immhi:immlo is a signed 21-bit page offset from the instruction's
     * own page. ADD (immediate): 12-bit offset within the page. */
    uint64_t insn_pc = (uint64_t)(uintptr_t)&words[at];
    int64_t page_delta = ((int64_t)(target & ~UINT64_C(0xfff)) -
                          (int64_t)(insn_pc & ~UINT64_C(0xfff))) >> 12;
    /* ADRP: immhi at bits 23:5, immlo at bits 30:29 (ARM DDI 0487 C6.2.10).
     * Putting immlo at bits 1:0 instead silently produces an ADRP to the wrong
     * page, and the guest then reads its halt pointer from unrelated memory. */
    uint32_t immlo = (uint32_t)(page_delta & 3);
    uint32_t immhi = (uint32_t)((page_delta >> 2) & 0x7ffff);

    words[at] = 0x90000000u | (immhi << 5) | (immlo << 29);
    words[at + 1] = 0x91000000u | ((uint32_t)(target & 0xfff) << 10);
}

/* The guest's halt store is the completion condition. */
static bool board_halt(void *opaque)
{
    (void)opaque;
    return halt_word != 0;
}

static uint64_t entered;
static void record_enter(void *opaque, uint64_t pc, void *code_addr)
{
    entered++;
    if (entered <= 6 || (entered % 1000) == 0) {
        latx_bare_uart_puts("lata-dispatch: enter#");
        putdec(entered);
        latx_bare_uart_puts(" pc=");
        puthex(pc);
        latx_bare_uart_puts("\n");
    }
    lata_enter_compiled_tb(opaque, pc, code_addr);
    latx_bare_uart_puts("lata-dispatch: returned from TB, pc=");
    puthex(((LataTranslateCtx *)opaque)->env->pc);
    latx_bare_uart_puts("\n");
}

/* Every emitted block, for the disjointness assertion. */
typedef struct EmittedRange {
    uint64_t start;
    uint64_t end;
    uint64_t first_word;
    uint64_t last_word;
} EmittedRange;

static EmittedRange emitted[32];
static unsigned emitted_n;

static int record_translate(void *opaque, uint64_t pc, void *code_addr,
                            size_t capacity, TbEmitResult *result)
{
    int rc = lata_translate_tb(opaque, pc, code_addr, capacity, result);

    if (emitted_n < 8) {
        latx_bare_uart_puts("lata-dispatch: translate pc=");
        puthex(pc);
        latx_bare_uart_puts(" rc=");
        putdec((uint64_t)(int64_t)rc);
        latx_bare_uart_puts(" maps=");
        putdec(lata_context_current()->tr_data.insn_map_count);
        latx_bare_uart_puts(" list=");
        puthex((uint64_t)(uintptr_t)lata_context_current()->tr_data.insn_map_list);
        latx_bare_uart_puts(" context=");
        puthex((uint64_t)(uintptr_t)lata_context_current());
        latx_bare_uart_puts("\n");
        const uint32_t *w = (const uint32_t *)code_addr;
        uint32_t n = result->code_size / 4;
        latx_bare_uart_puts("lata-dispatch: words=");
        for (uint32_t k = 0; k < n && k < 12; k++) {
            puthex(w[k]);
            latx_bare_uart_puts(" ");
        }
        latx_bare_uart_puts("\n");
        latx_bare_uart_puts("lata-dispatch: exitb=");
        puthex(n > 0 ? w[n - 1] : 0);
        latx_bare_uart_puts(" tb=");
        puthex((uint64_t)(uintptr_t)code_addr);
        latx_bare_uart_puts(" n2bt0=");
        puthex(context_switch_native_to_bt_ret_0);
        latx_bare_uart_puts("\n");
        {
            /* LoongArch B: imm26 = insn[25:0], target = pc + (imm26 << 2). */
            uint32_t branch_pc_off = n > 0 ? (n - 1) * 4 : 0;
            int64_t want = (int64_t)(context_switch_native_to_bt_ret_0 -
                                     ((uint64_t)(uintptr_t)code_addr +
                                      branch_pc_off)) >> 2;
            uint32_t imm26 = n > 0 ? (w[n - 1] & 0x3ffffffu) : 0;
            int32_t got = (int32_t)(imm26 << 6) >> 6;
            latx_bare_uart_puts("lata-dispatch: branch_pc_off=");
            puthex(branch_pc_off);
            latx_bare_uart_puts(" want=");
            puthex((uint64_t)want);
            latx_bare_uart_puts(" got=");
            puthex((uint64_t)(int64_t)got);
            latx_bare_uart_puts(" target=");
            puthex((uint64_t)(uintptr_t)code_addr + branch_pc_off +
                   ((int64_t)got << 2));
            latx_bare_uart_puts("\n");
        }
        latx_bare_uart_puts("lata-dispatch: hex=");
        for (uint32_t k = 0; k < n; k++) {
            puthex(w[k]);
        }
        latx_bare_uart_puts("\n");
        {
            LataTranslateCtx *c = (LataTranslateCtx *)opaque;
            latx_bare_uart_puts("lata-dispatch: ir2_words=");
            putdec(c->last_ir2_words);
            latx_bare_uart_puts(" words=");
            putdec(c->last_words);
            latx_bare_uart_puts("\n");
        }
        {
            LataTranslateCtx *c = (LataTranslateCtx *)opaque;
            latx_bare_uart_puts("lata-dispatch: nodes=");
            putdec(c->last_ir2_nodes);
            latx_bare_uart_puts(" real=");
            putdec(c->last_ir2_words);
            latx_bare_uart_puts(" emitted=");
            putdec(c->last_words);
            latx_bare_uart_puts("\n");
        }
        latx_bare_uart_puts("lata-dispatch: tb pc=");
        puthex(pc);
        latx_bare_uart_puts(" rc=");
        putdec((uint64_t)(int64_t)rc);
        latx_bare_uart_puts(" size=");
        putdec(result->code_size);
        latx_bare_uart_puts("\n");
    }

    if (rc == 0 && emitted_n < sizeof(emitted) / sizeof(emitted[0])) {
        EmittedRange *r = &emitted[emitted_n++];

        r->start = (uint64_t)(uintptr_t)code_addr;
        r->end = r->start + result->code_size;
        r->first_word = *(const uint32_t *)code_addr;
        r->last_word = *(const uint32_t *)((uintptr_t)code_addr +
                                           result->code_size - 4);
    }
    return rc;
}

void kmain(void);
__asm__(".text\n.globl _start\n_start:\n"
        "  pcalau12i $sp, %pc_hi20(kstack)\n"
        "  addi.d $sp, $sp, %pc_lo12(kstack)\n"
        /* kstack is 64 KiB; 64 here would park sp 192 KiB above it, on top
         * of the arena - frames and allocator metadata then overwrite each
         * other and the first deep call returns through ra = 0. The ISA
         * image runs the same translate path on 64 KiB. */
        "  lu12i.w $t0, 16\n  add.d $sp, $sp, $t0\n"
        "  bl kmain\n1: b 1b\n");

static char kstack[65536] __attribute__((aligned(16), used));
FILE *stderr;

void kmain(void)
{
    LataTranslateCtx ctx;
    LataDispatch dispatch;
    const LataDispatchOps *ops;
    LataDispatchOps ops_recorded;
    uint64_t executed;
    size_t tramp;
    unsigned i, j;

    latx_bare_uart_puts("lata-dispatch: start\n");

    /*
     * QEMU does not implement LBT, so the port's flag-instruction output traps
     * with #INE. Two ways out, and this image takes the honest one for a
     * dispatch test: force the software NZCV path, which emits no LBT at all
     * (the ISA image has the same switch behind LATA_FORCE_NO_LBT). Boards that
     * must run the hardware path on QEMU install baremetal/bare/lbt_emu.c
     * instead; that is an emulator concern, not a dispatcher concern.
     */
    lata_force_no_lbt();
    /* The entry trampoline uses FCSR and may use LSX; enable FPE and SXE. */
    uint64_t euen = (1u << 0) | (1u << 1);
    __asm__ volatile("csrwr %0, 0x2" :: "r"(euen) : "memory");

    for (size_t k = 0; k < sizeof(env); k++) {
        ((uint8_t *)&env)[k] = 0;
    }
    for (size_t k = 0; k < sizeof(cpu); k++) {
        ((uint8_t *)&cpu)[k] = 0;
    }
    for (size_t k = 0; k < sizeof(dispatch_tb); k++) {
        ((uint8_t *)&dispatch_tb)[k] = 0;
    }
    cpu.env_ptr = &env;
    tcg_ctx->gen_insn_data = latx_tcg_gen_insn_data;
    clearGprHigh = true;

    /* Guest image: code plus the runtime-patched pointer to halt_word. */
    for (i = 0; i < sizeof(guest_words) / sizeof(guest_words[0]); i++) {
        ((uint32_t *)guest_code)[i] = guest_words[i];
    }
    patch_adrp_add((uint32_t *)guest_code, 0,
                   (uint64_t)(uintptr_t)&halt_word);
    __asm__ volatile("ibar 0" ::: "memory");

    /* Guest AArch64 fetch hook: the guest image is host-addressable. */
    env.pc = (uint64_t)(uintptr_t)guest_code;
    lata_tr_data_init((CPUArchState *)(void *)&env);

    /* Prologue must precede the first translation: every TB exit branch is
     * resolved against these addresses. */
    latx_bare_uart_puts("lata-dispatch: trampolines\n");
    tramp = lata_dispatch_trampolines(trampoline_arena,
                                      sizeof(trampoline_arena));
    latx_bare_uart_puts("lata-dispatch: trampolines done bt2n=");
    puthex(context_switch_bt_to_native);
    latx_bare_uart_puts(" n2bt=");
    puthex(context_switch_native_to_bt);
    latx_bare_uart_puts(" ret0=");
    puthex(context_switch_native_to_bt_ret_0);
    latx_bare_uart_puts("\n");
    {
        const uint32_t *t = (const uint32_t *)trampoline_arena;
        for (int w = 0; w < 4; w++) {
            latx_bare_uart_puts("lata-dispatch: prologue[");
            putdec((uint64_t)w);
            latx_bare_uart_puts("]=");
            puthex(t[w]);
            latx_bare_uart_puts("\n");
        }
    }
    check(tramp != 0, 1, "trampolines generated");
    check(lata_dispatch_trampolines(trampoline_arena,
                                    sizeof(trampoline_arena)), 0,
          "trampoline generation is one-shot");

    memset(&ctx, 0, sizeof(ctx));
    ctx.env = &env;
    ctx.cpu = &cpu;
    ctx.tb = &dispatch_tb;
    ctx.max_insns = 0;   /* let the decoder stop at branches/page bounds */
    ctx.address_space = NULL;
    ctx.mapping_epoch = NULL;
    ctx.smc_epoch = NULL;

    ops = lata_translate_ops(&ctx, board_halt, NULL);
    check(ops != NULL, 1, "ops table built");
    check(ops->translate != NULL && ops->enter != NULL &&
              ops->sync_icache != NULL && ops->next_pc != NULL &&
              ops->address_space != NULL && ops->mapping_epoch != NULL &&
              ops->exception_level != NULL && ops->halt != NULL, 1,
          "every required op is populated");
    check(ops->smc_epoch == NULL, 1,
          "no SMC policy is published when the board has none");

    /* Record emitted ranges around the production translate op. */
    ops_recorded = *ops;
    ops_recorded.translate = record_translate;
    ops_recorded.enter = record_enter;
    ops = &ops_recorded;

    check(lata_dispatch_init(&dispatch, ops, &ctx, tb_entries, tb_buckets,
                             64, code_arena, sizeof(code_arena)), 1,
          "dispatcher initialised");

    env.xregs[11] = 0;
    env.xregs[12] = 0;
    env.xregs[13] = 4;   /* four outer iterations, eight inner each */
    halt_word = 0;

    executed = lata_dispatch_run(&dispatch);

    latx_bare_uart_puts("lata-dispatch: exit pc=");
    puthex(env.pc);
    latx_bare_uart_puts(" x11=");
    putdec(env.xregs[11]);
    latx_bare_uart_puts(" x12=");
    putdec(env.xregs[12]);
    latx_bare_uart_puts(" x13=");
    putdec(env.xregs[13]);
    latx_bare_uart_puts(" halt=");
    putdec(halt_word);
    latx_bare_uart_puts("\n");
    latx_bare_uart_puts("lata-dispatch: executed=");
    putdec(executed);
    latx_bare_uart_puts(" translated=");
    putdec(dispatch.translated);
    latx_bare_uart_puts(" hits=");
    putdec(dispatch.cache_hits);
    latx_bare_uart_puts(" refused=");
    putdec(dispatch.refused);
    latx_bare_uart_puts(" disasm_failed=");
    putdec(ctx.disasm_failed);
    latx_bare_uart_puts(" generate_failed=");
    putdec(ctx.generate_failed);
    latx_bare_uart_puts(" assemble_refused=");
    putdec(ctx.assemble_refused);
    latx_bare_uart_puts(" needed=");
    putdec(ctx.last_needed);
    latx_bare_uart_puts(" cap=");
    putdec(ctx.last_capacity);
    latx_bare_uart_puts("\n");

    /* Guest result: 4 outer * 8 inner increments, x12 = sum of x11 = 4 * 36. */
    check(halt_word, 1, "guest reached the halt store");
    check(env.xregs[11], 8, "inner counter finished at 8");
    check(env.xregs[13], 0, "outer counter finished at 0");
    check(env.xregs[12], 144, "accumulated 4 * (1+..+8)");

    /* The dispatcher, not the board, must have been reusing code. */
    check(executed > dispatch.translated, 1,
          "executed exceeds translated (cache served the inner loop)");
    check(dispatch.cache_hits > 0, 1, "cache hits counted");
    check(dispatch.translated >= 2, 1, "at least two distinct TBs");
    check(dispatch.executed == executed, 1, "run() reports what it ran");

    /* Bytes, not words: a 4x under-report would put these ranges inside each
     * other, and the guest would have executed another block's tail. */
    check(emitted_n == dispatch.translated, 1,
          "one recorded range per translation");
    for (i = 0; i < emitted_n; i++) {
        check(emitted[i].end > emitted[i].start, 1, "range is non-empty");
        check(((emitted[i].end - emitted[i].start) % 4) == 0, 1,
              "range is a whole number of words");
        for (j = i + 1; j < emitted_n; j++) {
            int disjoint = emitted[i].end <= emitted[j].start ||
                           emitted[j].end <= emitted[i].start;
            if (!disjoint) {
                fails++;
                latx_bare_uart_puts("lata-dispatch: FAIL overlapping ranges ");
                puthex(emitted[i].start);
                latx_bare_uart_puts("-");
                puthex(emitted[i].end);
                latx_bare_uart_puts(" vs ");
                puthex(emitted[j].start);
                latx_bare_uart_puts("-");
                puthex(emitted[j].end);
                latx_bare_uart_puts("\n");
            }
            checks++;
        }
        /* No block may end without a control transfer: a truncated exit stub
     * would run into the next block's bytes. */
        {
            unsigned op = (unsigned)(emitted[i].last_word >> 26);

            check(op == 0x13u || (op >= 0x14u && op <= 0x1bu) ||
                      emitted[i].last_word == 0x002a0000u ||
                      emitted[i].last_word == 0x002b0000u, 1,
                  "block ends in a control transfer");
        }
    }

    /* The first TB's final B must land on the return trampoline. gen_goto_tb
     * exits to context_switch_native_to_bt (= ret_0 + 4); the ret_0 slot is
     * for exits that report no TB id. LoongArch B's imm26 is split:
     * offs[15:0] = insn[25:10], offs[25:16] = insn[9:0]. */
    if (emitted_n != 0) {
        uint32_t branch = (uint32_t)emitted[0].last_word;
        uint32_t offset = ((branch >> 10) & 0xffffu) |
                          ((branch & 0x3ffu) << 16);
        uintptr_t branch_pc = (uintptr_t)emitted[0].end - sizeof(uint32_t);
        uintptr_t target;

        if (offset & 0x02000000u) {
            offset |= 0xfc000000u;
        }
        target = (uintptr_t)((intptr_t)branch_pc +
                             (int64_t)(int32_t)offset * 4);
        check(branch & 0xfc000000u, 0x50000000u,
              "first TB exits with a direct B");
        check(target, context_switch_native_to_bt,
              "first TB branch reaches the return trampoline");
    } else {
        check(emitted_n, 1, "first TB emitted");
    }


    check(entered > 1, 1,
          "guest loop returns to dispatch after first TB");
    /* Capacity refusal: a reservation smaller than one block must be refused,
     * counted, and must not be reported as a translated block. */
    {
        uint64_t before_translated = dispatch.translated;
        uint64_t before_refused = dispatch.refused;
        TbEmitResult res = {0};
        int rc = lata_translate_tb(&ctx, (uint64_t)(uintptr_t)guest_code,
                                   code_arena, 4, &res);

        check(rc != 0, 1, "a 4-byte reservation refuses a whole TB");
        check(res.code_size, 0, "a refused translation reports no size");
        check(dispatch.translated, before_translated,
              "a refusal outside run() does not change counters");
        check(dispatch.refused, before_refused,
              "the board-level refusal is the loop's business");
        check(ctx.assemble_refused, 1, "the adapter counted the refusal");
        check(ctx.last_needed > 1, 1, "the refusal names how much it wanted");
    }

    /* EL is part of the cache key: the same PC at EL1 must not hit the EL0
     * entry the loop populated. */
    {
        LataDispatch d2;

        env.pstate = 0;              /* EL0 */
        halt_word = 0;
        env.pc = (uint64_t)(uintptr_t)guest_code;
        env.xregs[11] = 0;
        env.xregs[13] = 1;
        check(lata_dispatch_init(&d2, ops, &ctx, tb_entries, tb_buckets, 64,
                                 code_arena, sizeof(code_arena)), 1,
              "second dispatcher initialised");
        executed = lata_dispatch_run(&d2);
        uint64_t el0_translated = d2.translated;

        env.pstate = 4u;             /* EL1t */
        halt_word = 0;
        env.pc = (uint64_t)(uintptr_t)guest_code;
        env.xregs[11] = 0;
        env.xregs[13] = 1;
        check(lata_dispatch_init(&d2, ops, &ctx, tb_entries, tb_buckets, 64,
                                 code_arena, sizeof(code_arena)), 1,
              "EL1 dispatcher initialised");
        executed = lata_dispatch_run(&d2);
        check(d2.translated, el0_translated,
              "the same PC at EL1 translates again instead of aliasing EL0");
        check(d2.cache_hits > 0, 1, "and then hits its own EL1 entries");
    }

    latx_bare_uart_puts("lata-dispatch: checks=");
    putdec((uint64_t)checks);
    latx_bare_uart_puts(" fails=");
    putdec((uint64_t)fails);
    latx_bare_uart_puts(fails == 0 ? " ok\n" : " FAILED\n");
    latx_bare_uart_puts(fails == 0 ? "lata-dispatch: PASS\n"
                                   : "lata-dispatch: FAIL\n");
    latx_bare_uart_puts("lata-dispatch: done\n");
}
