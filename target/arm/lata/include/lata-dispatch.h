#ifndef LATA_DISPATCH_H
#define LATA_DISPATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "loongemu/lata_dispatch.h"
#include "exec/exec-all.h"          /* TranslationBlock, CPUState, TCG_MAX_INSNS */
#include "target/arm/cpu.h"         /* CPUARMState */

/*
 * LATA's implementation of the embedder side of LataDispatchOps.
 *
 * src/lata_dispatch.c owns the cache, the arena and the safepoint rules; it has
 * no idea how to turn AArch64 bytes into LoongArch bytes. This file is that
 * missing half, and it is the only place that knows the ordering
 * `target_disasm -> tr_init -> tr_ir2_generate -> tr_ir2_assemble` and the unit
 * conversion the dispatcher's arithmetic depends on.
 *
 * One conversion is load-bearing and is the reason this adapter exists rather
 * than a function pointer duplicated per board:
 *
 *   code_size   tr_ir2_assemble() reports a WORD count; TbEmitResult.code_size
 *               is BYTES. Under-reporting by 4x is not caught by the
 *               dispatcher's `code_size > capacity` check, and the next TB then
 *               overwrites this one's tail. The adapter uses the bounded
 *               assemble, which refuses a block that does not fit, so the
 *               reservation is never exceeded and the size is exact.
 *
 * guest_size is TranslationBlock::size (bytes), not insn count, because the
 * dispatcher reports guest coverage in bytes.
 *
 * The adapter is embedder-neutral: it needs one CPUARMState, one CPUState that
 * points at it, and an arena it is given.
 */

typedef struct LataTranslateCtx {
    CPUARMState *env;
    CPUState *cpu;
    /* Scratch TranslationBlock reused across translations: the dispatcher calls
     * translate() serially, and a per-call block would need a heap. */
    TranslationBlock *tb;
    /* Bounded instruction count per TB. 0 means "let the decoder decide"
     * (TCG_MAX_INSNS). */
    int max_insns;

    /*
     * Optional queries. NULL means "no policy", which the dispatcher documents
     * as a deliberate choice rather than an oversight:
     *   address_space  translation-table root; 0 while the MMU is not modelled
     *   mapping_epoch  direct-mapping generation; 0 when none is installed
     *   smc_epoch      guest code-change epoch; NULL when there is no SMC policy
     */
    uint64_t (*address_space)(void *opaque);
    uint64_t (*mapping_epoch)(void *opaque);
    uint64_t (*smc_epoch)(void *opaque);
    void *query_opaque;

    /* Diagnostics, read by the board after a run. */
    uint64_t disasm_failed;
    uint64_t generate_failed;
    uint64_t assemble_refused;
    uint32_t last_needed;    /* words the refused block wanted */
    uint32_t last_capacity;  /* bytes the dispatcher had reserved */
    uint32_t last_ir2_words;    /* port counter used to compute exit offsets */
    uint32_t last_ir2_nodes;    /* scratch allocations, including removed nodes */
    uint32_t last_words;        /* emitted LoongArch machine words */
} LataTranslateCtx;

/*
 * The translate/enter/sync/next_pc/EL callbacks over `ctx`. `halt` differs per
 * embedder (a terminal PC, a budget, a memory word), so it is passed in.
 *
 * The returned ops table is a static copy: one dispatcher per process, which is
 * what the port's one-shot prologue generation already assumes. Call once per
 * run, before lata_dispatch_init().
 */
const LataDispatchOps *lata_translate_ops(LataTranslateCtx *ctx,
                                          bool (*halt)(void *opaque),
                                          void *halt_opaque);

/*
 * The translate callback alone, for an embedder that builds its own ops table.
 * Honours `capacity`; never writes past it.
 */
int lata_translate_tb(void *opaque, uint64_t pc, void *code_addr,
                      size_t capacity, TbEmitResult *result);

/* Publish freshly assembled code to the instruction stream (ibar 0). This is
 * what the dispatcher calls, so the embedder never has to remember it. */
void lata_sync_icache(void *opaque, void *code_addr, size_t len);

/* Enter one already-assembled TB through the port's context-switch entry, so
 * the prologue/epilogue bind the guest register file around the call. */
void lata_enter_compiled_tb(void *opaque, uint64_t pc, void *code_addr);

/*
 * Generate the port's entry/exit trampolines into `code` (capacity `size`).
 * Returns the bytes used, or 0 when the port already generated them or the
 * buffer is too small. The caller must `ibar 0` afterwards if its I-cache is
 * not coherent with stores. (The adapter's own assembler path is followed by
 * the dispatcher's sync_icache op, which does exactly that.)
 *
 * The trampolines must live within +/-128 MiB of every TB's code, because the
 * TB exit stub reaches them with a 26-bit branch. The adapter checks that at
 * translate time and refuses a TB it could not reach.
 */
size_t lata_dispatch_trampolines(void *code, size_t size);

/* Total bytes lata_dispatch_trampolines() can ever emit. */
#define LATA_TRAMPOLINE_SIZE 8192u

#endif /* LATA_DISPATCH_H */
