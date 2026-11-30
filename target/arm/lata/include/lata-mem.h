#ifndef LATA_MEM_H
#define LATA_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "target/arm/cpu.h"

/*
 * Unified guest memory contract shared by scalar, NEON, and SVE paths.
 *
 * `probe()` / `load()` / `store()` are the checked path: they return an
 * architectural status so precise synchronous Data Aborts or suppressed FFR
 * updates stay exact. Everything that is not positively admitted for inline
 * host access goes through them.
 *
 * Inline direct access is a separate, explicitly claimed capability. A span
 * [vaddr, vaddr+size) may be lowered to raw host loads/stores only when the
 * provider publishes a `LataGuestMemDirectPolicy` that can prove all three of:
 *
 *   mapping      the entire range is one contiguous host-accessible mapping at
 *                `vaddr` (not device/MMIO), with guest bytes at that address;
 *   permission   a write span is only accepted when the guest may write it,
 *                and the proof is against the *current* translation regime;
 *   invalidation `epoch()` changes whenever any mapping or permission change
 *                could invalidate a span that was previously accepted.
 *
 * LATA never trusts the state observed at translation time: emitted code
 * carries the epoch it was translated under and calls
 * lata_guest_mem_direct_admit() before every direct span. A changed epoch, a
 * rejected span, or a provider that publishes no policy drops that access to
 * the checked path. The default provider publishes no policy, so no inline
 * direct access is reachable at all.
 */
typedef struct LataGuestMemDirectPolicy {
    /* Diagnostic name; never NULL for a policy that is actually installed. */
    const char *name;
    /* Monotonic mapping/permission generation. */
    uint64_t (*epoch)(CPUARMState *env);
    /* Per-span proof that the whole range is one directly accessible,
     * correctly aligned mapping with the requested guest permission. It must
     * be cheap and side-effect free (it runs on the hot path). */
    bool (*span_admissible)(CPUARMState *env, uint64_t vaddr, uint64_t size,
                            bool is_write);
    /*
     * Host displacement of an admitted span: the native accesses run at
     * `vaddr + host_offset(env, vaddr)`. NULL means 0 - the provider's host
     * mapping really does sit at the guest VA (the bare-metal harness).
     * Called only after span_admissible said yes; must be cheap.
     */
    uint64_t (*host_offset)(CPUARMState *env, uint64_t vaddr);
} LataGuestMemDirectPolicy;
typedef enum {
    LATA_MEM_OK = 0,
    LATA_MEM_FAULT_TRANSLATION = 1,
    LATA_MEM_FAULT_PERMISSION = 2,
    LATA_MEM_FAULT_ALIGNMENT = 3,
    LATA_MEM_FAULT_UNMAPPED = 4,
} LataGuestMemStatus;

#define LATA_MEM_PERM_NONE 0u
#define LATA_MEM_PERM_READ (1u << 0)
#define LATA_MEM_PERM_WRITE (1u << 1)
#define LATA_MEM_PERM_RW (LATA_MEM_PERM_READ | LATA_MEM_PERM_WRITE)
typedef enum DirectSpanStatus {
    LATA_DIRECT_SPAN_REJECTED = 0,
    LATA_DIRECT_SPAN_ADMITTED = 1,
} DirectSpanStatus;

/* Runtime evidence for one direct span. host_address is vaddr and is valid
 * only when status is ADMITTED; otherwise use the checked path. */
typedef struct DirectSpan {
    uint64_t host_address;
    uint64_t span_size;
    uint64_t mapping_epoch;
    uint32_t permissions; /* Required LATA_MEM_PERM_* for this access. */
    uint64_t fault_pc;
    DirectSpanStatus status;
} DirectSpan;

typedef struct LataGuestMemOps {
    LataGuestMemStatus (*probe)(CPUARMState *env, uint64_t vaddr,
                                size_t size, bool is_write, bool clean_tbi);
    LataGuestMemStatus (*load)(CPUARMState *env, uint64_t vaddr,
                               size_t size, bool is_signed,
                               uint64_t *out_value);
    LataGuestMemStatus (*store)(CPUARMState *env, uint64_t vaddr,
                                size_t size, uint64_t value);
    /*
     * NULL means "this provider cannot prove inline host access"; every
     * access is then lowered through probe/load/store.
     */
    const LataGuestMemDirectPolicy *direct;
    /*
     * Byte-buffer transfer for spans wider than 8 bytes (SIMD/vector). NULL
     * means the lowering must split the span into 8-byte provider calls.
     */
    LataGuestMemStatus (*load_bytes)(CPUARMState *env, uint64_t vaddr,
                                     void *dst, size_t size);
    LataGuestMemStatus (*store_bytes)(CPUARMState *env, uint64_t vaddr,
                                      const void *src, size_t size);
    /*
     * Unprivileged (LDTR/STTR) accesses: performed with the EL0 view of the
     * mapping. NULL means the provider has no permission model to violate -
     * the wrappers fall back to load/store (the bare-metal identity
     * harness); a provider with an MMU must implement them.
     */
    LataGuestMemStatus (*load_unpriv)(CPUARMState *env, uint64_t vaddr,
                                      size_t size, bool is_signed,
                                      uint64_t *out_value);
    LataGuestMemStatus (*store_unpriv)(CPUARMState *env, uint64_t vaddr,
                                       size_t size, uint64_t value);
    /*
     * Declared environment property, not a probe result: the loader maps every
     * guest VA at the same host address and applies no permission model of its
     * own.  Only the bare-metal harness may claim this; a custom provider
     * leaves it false and its accesses go through load/store instead.
     */
    bool va_is_hpa_identity;
} LataGuestMemOps;

extern const LataGuestMemOps lata_default_guest_mem_ops;

/* The bare-build allocator (defined in target/arm/lata/mem.c; mm_realloc in
 * latx/runtime/state.c's shape). Retained translator sources call these; the
 * declarations live here so those sources need no LATX-side header. */
void *mm_calloc(int num, int size);
void *mm_realloc(void *ptr, int size);
void mm_free(void *ptr);

void lata_set_guest_mem_ops(const LataGuestMemOps *ops);
const LataGuestMemOps *lata_get_guest_mem_ops(void);

LataGuestMemStatus lata_guest_mem_probe(CPUARMState *env, uint64_t vaddr,
                                        size_t size, bool is_write,
                                        bool clean_tbi);
LataGuestMemStatus lata_guest_mem_load(CPUARMState *env, uint64_t vaddr,
                                       size_t size, bool is_signed,
                                       uint64_t *out_value);
LataGuestMemStatus lata_guest_mem_store(CPUARMState *env, uint64_t vaddr,
                                        size_t size, uint64_t value);
/* The LDTR/STTR form: the access uses the EL0 view of the mapping (UAO=1
 * restores the EL1 view); PAN does not apply. Providers without an unpriv
 * opinion fall back to load/store. */
LataGuestMemStatus lata_guest_mem_load_unpriv(CPUARMState *env, uint64_t vaddr,
                                              size_t size, bool is_signed,
                                              uint64_t *out_value);
LataGuestMemStatus lata_guest_mem_store_unpriv(CPUARMState *env,
                                               uint64_t vaddr, size_t size,
                                               uint64_t value);

/* Direct-access contract. `available()` gates code generation: when it is
 * false the lowering must not emit an inline host access at all. */
bool lata_guest_mem_direct_available(void);
/* True when inline host access is justified (a direct policy is published, or
 * the provider declares the identity environment). Scalar/NEON lowering uses
 * direct admission for policies and the identity path otherwise. */
bool lata_guest_mem_inline_host_access_ok(void);
/* Epoch to embed in code generated now; 0 when no policy is installed. */
uint64_t lata_guest_mem_direct_epoch(void);
/* Runtime admission for one span. `translation_epoch` is the value observed
 * when the block was translated: any change re-routes the access to the
 * checked path instead of using a possibly stale mapping proof. */
bool lata_guest_mem_direct_admit(CPUARMState *env, uint64_t vaddr,
                                 uint64_t size, bool is_write,
                                 uint64_t translation_epoch);

/* The host displacement the admission emitter needs: an admitted span is
 * accessed at `vaddr + delta`. Returns LATA_DIRECT_SPAN_REJECTED_DELTA when
 * the span is not admitted (the caller must take the checked path). */
#define LATA_DIRECT_SPAN_REJECTED_DELTA ((int64_t)INT64_MIN)
int64_t lata_guest_mem_direct_admit_delta(CPUARMState *env, uint64_t vaddr,
                                          uint64_t size, bool is_write,
                                          uint64_t translation_epoch);

/* Apply runtime admission and record its result. A rejected span is not itself
 * an architectural fault; the caller must execute the checked access using
 * fault_pc if that path reports an error. */
bool lata_guest_mem_direct_span_admit(CPUARMState *env, uint64_t vaddr,
                                      uint64_t size, bool is_write,
                                      uint64_t translation_epoch,
                                      uint64_t fault_pc, DirectSpan *span);

/* Configure test/MMU fault windows on env->sve_ctrl. */
void lata_guest_mem_clear_fault_regions(CPUARMState *env);
bool lata_guest_mem_add_fault_region(CPUARMState *env, uint64_t base,
                                     uint64_t size, uint32_t perm);

/* Helper entry points invoked by generated IR2 (returning 0 on OK, else LataGuestMemStatus). */
uint64_t lata_guest_mem_load_checked(CPUARMState *env, uint64_t vaddr,
                                     uint32_t size_and_flags, uint64_t *out_val);
uint64_t lata_guest_mem_store_checked(CPUARMState *env, uint64_t vaddr,
                                      uint32_t size_and_flags, uint64_t val);

/*
 * Translate a LataGuestMemStatus into an AArch64 Data Fault Status Code.
 *
 * The internal enum values are an implementation detail: they are not ESR
 * encodings (DFSC 0b000010 is "address size fault, level 2", not "permission"),
 * so they must never be OR-ed into a syndrome word. Each architectural class
 * gets its own code:
 *
 *   LATA_MEM_FAULT_TRANSLATION / UNMAPPED -> translation fault, level 3 (0x07)
 *   LATA_MEM_FAULT_PERMISSION            -> permission fault, level 3 (0x0f)
 *   LATA_MEM_FAULT_ALIGNMENT             -> alignment fault          (0x21)
 *   anything else (including OK)         -> synchronous external abort (0x10)
 *
 * Level 3 is used for translation/permission faults because the generic guest
 * memory interface does not report the level at which the walk failed; the
 * final level is the only claim that cannot understate the fault.
 */
uint32_t lata_guest_mem_status_to_dfsc(uint32_t status);

/* Takes the architectural Data Abort: ESR.EC = 0x25 with the DFSC derived from
 * `status`, FAR/HPFAR-like state latched in env->sve_ctrl, and the guest PC set
 * to the faulting instruction. */
void lata_guest_mem_raise_fault(CPUARMState *env, uint64_t fault_pc,
                                  uint64_t vaddr, uint32_t is_write,
                                  uint32_t status);

#endif
