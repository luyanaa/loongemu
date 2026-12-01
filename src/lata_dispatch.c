/*
 * LATA multi-TB dispatch loop: cache emitted host code by (pc, address
 * space, exception level) and follow env.pc until the embedder halts.
 */
#include "loongemu/lata_dispatch.h"

#include <string.h>
#include <stddef.h>

static bool is_pow2(uint32_t v)
{
    return v != 0 && (v & (v - 1u)) == 0;
}

bool lata_dispatch_init(LataDispatch *d, const LataDispatchOps *ops,
                        void *opaque, TbCacheEntry *entries,
                        uint32_t *buckets, uint32_t capacity,
                        uint8_t *arena, uint32_t arena_size)
{
    if (d == NULL || ops == NULL || entries == NULL || buckets == NULL ||
        arena == NULL) {
        return false;
    }
    if (!is_pow2(capacity) || arena_size == 0) {
        return false;
    }
    /* Required callbacks: a NULL among these would crash the step loop. The
     * optional ones (sync_icache, smc_epoch) are documented as deliberate
     * NULLs when the embedder owns them. */
    if (ops->translate == NULL || ops->enter == NULL || ops->next_pc == NULL ||
        ops->address_space == NULL || ops->mapping_epoch == NULL ||
        ops->exception_level == NULL || ops->halt == NULL) {
        return false;
    }
    d->ops = ops;
    d->opaque = opaque;
    d->entries = entries;
    d->buckets = buckets;
    d->capacity = capacity;
    d->arena = arena;
    d->arena_size = arena_size;
    d->arena_used = 0;
    d->translated = 0;
    d->executed = 0;
    d->cache_hits = 0;
    d->reclaims = 0;
    d->refused = 0;
    d->smc_flushes = 0;
    d->epoch = 1;
    d->in_tb = 0;
    d->safepoint_violations = 0;
    d->smc_epoch_last = ops->smc_epoch != NULL ? ops->smc_epoch(opaque) : 0;
    if (tbc_init(&d->cache, entries, buckets, capacity) == 0) {
        return false;
    }
    return true;
}

void lata_dispatch_flush(LataDispatch *d)
{
    /*
     * Safepoint rule, enforced rather than assumed: while ops->enter is running,
     * the guest is executing code from this arena, so reclaiming it would hand
     * the next TB bytes that are still in use. Refuse and count instead of
     * silently corrupting state.
     */
    if (d == NULL || d->in_tb) {
        if (d != NULL) {
            d->safepoint_violations++;
        }
        return;
    }
    tbc_flush_all(&d->cache);
    /* The arena is only reclaimable together with the cache: every entry points
     * into it. */
    d->arena_used = 0;
    d->epoch++;
}

/*
 * Make room for one more TB: drop the cache, then reuse the arena from zero.
 * Returns false when the arena is already empty, i.e. a single TB does not fit
 * and flushing cannot help.
 */
static bool lata_dispatch_reclaim(LataDispatch *d)
{
    if (d->arena_used == 0 || d->in_tb) {
        return false;
    }
    tbc_flush_all(&d->cache);
    d->arena_used = 0;
    d->epoch++;
    d->reclaims++;
    return true;
}

/*
 * One dispatch step: SMC-epoch check, cache lookup, translate on a miss,
 * enter once. Returns false when the loop should stop (halt fired, a
 * translation failed, or the arena could not fit the block even after a
 * reclaim). The machine calls this from dispatch_once; the run loop below
 * calls it until halt.
 */
/* Phase timing, served by embedders that have a counter. The weak default
 * returns 0, and the accumulators then stay 0 (the host tests never pay a
 * syscall for instrumentation they did not ask for). Read-only for the
 * embedder: a boot harness prints the split between translation and
 * execution per progress line. */
__attribute__((weak)) uint64_t lata_time_now(void)
{
    return 0;
}

uint64_t lata_time_translate;
uint64_t lata_time_enter;

bool lata_dispatch_step(LataDispatch *d)
{
    uint64_t pc, asid, mapping_epoch;
    uint8_t el;
    TbCacheEntry *e;
    uint32_t off, capacity, bytes;
    TbEmitResult result;
    void *code;

    if (d == NULL || d->ops->halt(d->opaque)) {
        return false;
    }

    /*
     * SMC check before anything else: guest code may have changed since the
     * last dispatch, in which case every cached TB and the arena are suspect.
     * This is the dispatcher's half of LATR's fence.i + shootdown contract.
     */
    if (d->ops->smc_epoch != NULL) {
        uint64_t now = d->ops->smc_epoch(d->opaque);

        if (now != d->smc_epoch_last) {
            d->smc_epoch_last = now;
            tbc_flush_all(&d->cache);
            d->arena_used = 0;
            d->epoch++;
            d->smc_flushes++;
        }
    }

    pc = d->ops->next_pc(d->opaque);
    asid = d->ops->address_space(d->opaque);
    mapping_epoch = d->ops->mapping_epoch(d->opaque);
    el = d->ops->exception_level(d->opaque);

    e = tbc_lookup_mode(&d->cache, pc, mapping_epoch, asid, el, 0);
    if (e != NULL) {
        uint64_t t0 = lata_time_now();

        d->cache_hits++;
        code = (void *)(uintptr_t)e->code;
        d->in_tb = 1;
        d->ops->enter(d->opaque, pc, code);
        d->in_tb = 0;
        lata_time_enter += lata_time_now() - t0;
        d->executed++;
        return true;
    }

    /* Miss: emit into the arena, aligned so the next TB starts clean. */
    off = (d->arena_used + 15u) & ~15u;
    if (off >= d->arena_size) {
        /* Out of arena: reclaim and retry once. A TB larger than the whole
         * arena cannot be helped by a flush, so give up after one retry. */
        if (!lata_dispatch_reclaim(d)) {
            return false;
        }
        off = (d->arena_used + 15u) & ~15u;
        if (off >= d->arena_size) {
            return false;
        }
    }
    code = d->arena + off;
    capacity = d->arena_size - off;
    memset(&result, 0, sizeof(result));
    {
        uint64_t t0 = lata_time_now();
        int rc = d->ops->translate(d->opaque, pc, code, capacity, &result);

        lata_time_translate += lata_time_now() - t0;
        if (rc != 0 || result.code_size == 0) {
            return false;
        }
    }
    if (result.code_size > capacity) {
        d->refused++;
        return false;
    }
    bytes = result.code_size;
    if (d->ops->sync_icache != NULL) {
        d->ops->sync_icache(d->opaque, code, bytes);
    }
    d->translated++;
    e = tbc_insert_mode(&d->cache, pc, mapping_epoch, asid, el, 0);
    if (e != NULL) {
        e->code = (uint64_t)(uintptr_t)code;
        e->code_size = bytes;
    }
    d->arena_used = off + ((bytes + 15u) & ~15u);
    {
        uint64_t t0 = lata_time_now();

        d->in_tb = 1;
        d->ops->enter(d->opaque, pc, code);
        d->in_tb = 0;
        lata_time_enter += lata_time_now() - t0;
    }
    d->executed++;
    return true;
}

uint64_t lata_dispatch_run(LataDispatch *d)
{
    uint64_t ran = 0;

    if (d == NULL) {
        return 0;
    }
    while (lata_dispatch_step(d)) {
        ran++;
    }
    return ran;
}
