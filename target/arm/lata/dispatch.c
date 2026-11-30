/*
 * LATA -> LataDispatchOps: the embedder half of src/lata_dispatch.c.
 *
 * Ordering here is not arbitrary. `target_disasm()` fills the IR1 list and sets
 * TranslationBlock::icount/size; `tr_init()` resets the IR2 arena and the
 * register cache; `tr_ir2_generate()` lowers IR1 to IR2; the bounded assemble
 * refuses before touching the reservation if the block does not fit. Anything
 * that swaps those steps produces either an empty block or emitted code whose
 * reported size is a lie.
 */
#include "qemu/osdep.h"

#include <stddef.h>
#include <string.h>

#include "lata-dispatch.h"
#include "lata.h"
#include "env.h"
#include "target/arm/tcg/translate.h"
#include "tcg/tcg.h"

extern void target_disasm(TranslationBlock *tb, int *max_insns, CPUState *cpu);
extern bool tr_ir2_generate(TranslationBlock *tb);

/*
 * The exit stub reaches the trampolines with a 26-bit word-scaled branch, so a
 * TB outside this window cannot leave. Refusing the TB is the only honest
 * answer; silently emitting a truncated branch would send the guest somewhere
 * else entirely.
 */
#define LATA_BRANCH_RANGE (INT64_C(1) << 27)

/* Budget for one trampoline pair. Each is a few hundred bytes; the split keeps
 * them from ever colliding even if the epilogue grows. */
#define LATA_TRAMPOLINE_STRIDE 4096u

static void latch_pc(CPUARMState *env, uint64_t pc)
{
    if (env != NULL) {
        env->pc = pc;
    }
}

int lata_translate_tb(void *opaque, uint64_t pc, void *code_addr,
                      size_t capacity, TbEmitResult *result)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;
    TranslationBlock *tb;
    LataAssembleResult emit;
    int max_insns;

    if (ctx == NULL || ctx->env == NULL || ctx->cpu == NULL ||
        ctx->tb == NULL || code_addr == NULL || result == NULL) {
        return -1;
    }
    memset(result, 0, sizeof(*result));
    tb = ctx->tb;
    memset(tb, 0, sizeof(*tb));

    /*
     * The exit stub is a fixed branch out of the TB, so a TB the trampoline
     * cannot be reached from is not translatable. Check before spending the
     * translation; the loop counts the refusal as `refused`.
     */
    int64_t reach = (int64_t)context_switch_native_to_bt -
                    (int64_t)(intptr_t)code_addr;
    if (reach >= LATA_BRANCH_RANGE || reach <= -LATA_BRANCH_RANGE) {
        return -1;
    }

    /* Bind the port's context to this CPU. Idempotent after the first call:
     * lata_tr_data_init() only initialises the context once.
     *
     * The compat headers define CPUArchState as the *x86* state struct (it is
     * the LATX shape the stripped QEMU sources expect), so the port's own
     * signature names the wrong type on purpose: every caller passes a
     * CPUARMState*. Cast rather than change the port-wide declaration. */
    lata_tr_data_init((CPUArchState *)(void *)ctx->env);
    latch_pc(ctx->env, pc);

    tb->pc = pc;
    tb->tc.ptr = code_addr;
    tb->tc.size = capacity;
    /* Serial execution: no CF_PARALLEL, so barrier emission stays on the
     * single-vCPU path the port was validated with. */
    tb->cflags = 0;
    tb->flags = 0;

    max_insns = ctx->max_insns > 0 ? ctx->max_insns : TCG_MAX_INSNS;
    /* target_disasm() bounds this by the remaining page itself, so a caller's
     * larger request cannot translate across a page boundary. */
    target_disasm(tb, &max_insns, ctx->cpu);
    if (tb->icount == 0 || tb->size == 0) {
        ctx->disasm_failed++;
        return -1;
    }

    /* `lata_gen_mb()` dereferences this; leaving it NULL would turn a DMB in
     * the guest into a host null read. */
    tcg_ctx->gen_tb = tb;

    tr_init(tb);
    if (!tr_ir2_generate(tb)) {
        tr_fini();
        ctx->generate_failed++;
        return -1;
    }
    ctx->last_ir2_words = (uint32_t)lsenv->tr_data->real_ir2_inst_num;
    ctx->last_ir2_nodes = (uint32_t)lsenv->tr_data->ir2_inst_num_current;
    int words = tr_ir2_assemble_bounded(code_addr, capacity, &emit);
    ctx->last_words = (uint32_t)words;
    uint32_t published = (uint32_t)lsenv->tr_data->tb_insn_count;
    tr_fini();

    if (words < 0) {
        ctx->assemble_refused++;
        ctx->last_needed = emit.needed;
        ctx->last_capacity = (uint32_t)capacity;
        return -1;
    }

    /*
     * Bytes, not words. The dispatcher advances the arena by code_size and
     * refuses a translator that claims more than it reserved; an under-report
     * is invisible to that check and makes the next TB overwrite this one.
     */
    result->code_size = (uint32_t)words * (uint32_t)sizeof(uint32_t);
    result->guest_size = tb->size;
    result->recovery_count = published;
    result->flags = 0;
    return 0;
}

void lata_sync_icache(void *opaque, void *code_addr, size_t len)
{
    (void)opaque;
    (void)code_addr;
    (void)len;
    /*
     * LoongArch does not guarantee I-cache/D-cache coherency for instructions
     * written as data; `ibar 0` is the architecture's publish barrier. Doing it
     * here is what makes it the dispatcher's duty instead of every embedder's.
     */
    __asm__ volatile("ibar 0" ::: "memory");
}

/* Guest-PC ring, filled on every TB entry. A wedge post-mortem reads the
 * last 64 entered blocks and sees the loop's shape; the overhead is one
 * store per dispatch, which the Linux bring-up debug builds accept. */
uint64_t lata_pc_trace[64];
unsigned lata_pc_trace_idx;
/* The guest x0 at each entry, same indexing: shows whether a register
 * update inside the loop's TB survives the exit at all. */
uint64_t lata_x0_trace[64];

void lata_enter_compiled_tb(void *opaque, uint64_t pc, void *code_addr)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;

    lata_pc_trace[lata_pc_trace_idx & 63u] = pc;
    lata_x0_trace[lata_pc_trace_idx & 63u] =
        ctx != NULL && ctx->env != NULL ? ctx->env->xregs[0] : 0;
    lata_pc_trace_idx++;
    (void)pc; /* the TB writes env->pc itself on every exit path */
    if (ctx == NULL || ctx->env == NULL || code_addr == NULL) {
        return;
    }
    if (context_switch_bt_to_native == 0) {
        /* No trampolines: executing the TB raw would skip the guest register
         * file entirely, which is worse than stopping. */
        return;
    }
    ((void (*)(void *, void *))(uintptr_t)context_switch_bt_to_native)(
        ctx->env, code_addr);
}

size_t lata_dispatch_trampolines(void *code, size_t size)
{
    uint8_t *base = (uint8_t *)code;

    if (base == NULL || size < LATA_TRAMPOLINE_SIZE) {
        return 0;
    }
    if (context_switch_bt_to_native != 0) {
        /* One-shot: the port's prologue/epilogue are process globals, and every
         * TB's exit stub is linked against those exact addresses. */
        return 0;
    }
    context_switch_bt_to_native = 0;
    context_switch_native_to_bt = 0;
    context_switch_native_to_bt_ret_0 = 0;

    tcg_ctx->code_ptr = base;
    if (lata_gen_prologue(tcg_ctx) <= 0) {
        return 0;
    }
    tcg_ctx->code_ptr = base + LATA_TRAMPOLINE_STRIDE;
    if (lata_gen_epilogue(tcg_ctx) <= 0) {
        return 0;
    }
    __asm__ volatile("ibar 0" ::: "memory");
    return LATA_TRAMPOLINE_SIZE;
}

/* ---- the ops table ------------------------------------------------------ */

static uint64_t ops_next_pc(void *opaque)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;

    return ctx->env != NULL ? ctx->env->pc : 0;
}

static uint64_t ops_address_space(void *opaque)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;

    return ctx->address_space != NULL ? ctx->address_space(ctx->query_opaque)
                                      : 0;
}

static uint64_t ops_mapping_epoch(void *opaque)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;

    return ctx->mapping_epoch != NULL ? ctx->mapping_epoch(ctx->query_opaque)
                                      : 0;
}

static uint64_t ops_smc_epoch(void *opaque)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;

    return ctx->smc_epoch != NULL ? ctx->smc_epoch(ctx->query_opaque) : 0;
}

/*
 * Exception level from PSTATE.M[3:2]. The port already derives its own
 * `dc->current_el` from the same field, so keying the cache on it cannot
 * disagree with the translation that produced the block.
 */
static uint8_t ops_exception_level(void *opaque)
{
    LataTranslateCtx *ctx = (LataTranslateCtx *)opaque;

    if (ctx->env == NULL) {
        return 0;
    }
    return (uint8_t)(((uint32_t)ctx->env->pstate >> 2) & 3u);
}

/* Static storage: one dispatcher per process, matching the one-shot
 * trampolines above. */
static LataDispatchOps g_ops;

const LataDispatchOps *lata_translate_ops(LataTranslateCtx *ctx,
                                          bool (*halt)(void *opaque),
                                          void *halt_opaque)
{
    (void)halt;
    (void)halt_opaque;
    if (ctx == NULL) {
        return NULL;
    }
    memset(&g_ops, 0, sizeof(g_ops));
    g_ops.translate = lata_translate_tb;
    g_ops.sync_icache = lata_sync_icache;
    g_ops.enter = lata_enter_compiled_tb;
    g_ops.next_pc = ops_next_pc;
    g_ops.address_space = ops_address_space;
    g_ops.mapping_epoch = ops_mapping_epoch;
    g_ops.exception_level = ops_exception_level;
    /* NULL means "this embedder has no SMC policy", documented as a choice. */
    g_ops.smc_epoch = ctx->smc_epoch != NULL ? ops_smc_epoch : NULL;
    g_ops.halt = halt;
    return &g_ops;
}
