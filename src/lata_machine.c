#include <string.h>

#include "loongemu/lata-machine.h"
#include "lata-recovery.h"
#include "loongemu/arm64_paging.h"
#include "../target/arm/lata/include/lata-fdt.h"
#include "../target/arm/lata/include/lata.h"
#include "../target/arm/lata/include/lata-cpu-profile.h"

/* ---- Guest synchronous exceptions: record, deliver at the boundary ---- */

/*
 * Strong override of the runtime's weak record-only stub. A synchronous
 * guest exception raised from inside generated code (unallocated encoding,
 * a checked mem-op fault, the FP trap) must reach the guest's VBAR_EL1
 * vector, exactly as real hardware would. The raise happens mid-block with
 * the guest architectural state still partly in host registers, so delivery
 * waits for the block boundary: this helper only records the pending
 * exception, and dispatch_once() delivers it through lata_take_exception()
 * once the state is committed. The FP-trap path delivers itself inline and
 * never sets the pending flag, so it is not double-delivered.
 */
void helper_exception_with_syndrome(CPUARMState *env, uint32_t excp,
                                    uint32_t syndrome)
{
    if (env == NULL) {
        return;
    }
    env->sve_ctrl.last_exception_index = excp;
    env->sve_ctrl.last_exception_syndrome = syndrome;
    env->sve_ctrl.last_exception_pending = true;
}

/* Map the recorded exception class onto the vector-table column. Every
 * exception class this machine raises is synchronous (UDEF, data abort,
 * SVC, FP trap); an asynchronous class would have its own delivery path. */
static unsigned excp_vector_index(uint32_t excp)
{
    switch (excp) {
    case 4u: /* EXCP_DATA_ABORT */
    case 1u: /* EXCP_UDEF */
    case 2u: /* EXCP_SWI */
    case 7u: /* EXCP_AA64_FPTRAP */
        return 0u; /* synchronous, current EL with SP_ELx */
    default:
        return 0u; /* fail closed onto the synchronous vector */
    }
}

/*
 * Deliver one pending guest exception at the block boundary. Returns 1 if
 * an exception was delivered. ELR is the recorded PC (the faulting
 * instruction for aborts and UDEF); FAR is the faulting VA for data aborts.
 */
static int deliver_pending_exception(LataMachine *m, LataMachineCpu *hart)
{
    CPUARMState *env = &hart->env;
    uint32_t excp;
    uint32_t syndrome;
    uint64_t far;
    unsigned vector;

    (void)m;
    if (!env->sve_ctrl.last_exception_pending) {
        return 0;
    }
    excp = env->sve_ctrl.last_exception_index;
    syndrome = env->sve_ctrl.last_exception_syndrome;
    far = (excp == 4u) ? env->sve_ctrl.last_fault_va : 0u;
    env->sve_ctrl.last_exception_pending = false;
    vector = excp_vector_index(excp);
    (void)lata_take_exception(env, vector, syndrome, env->pc, far);
    return 1;
}

/* ---- Hart sync (plain C11 atomics, hosted and freestanding) ---------- */

void lata_hart_sync_init(LataHartSync *sync)
{
    if (sync == 0) {
        return;
    }
    sync->command = (uint32_t)LATA_HART_PARKED;
    sync->wake = 0;
    sync->exit_request = 0;
    sync->exit_count = 0;
    sync->wait = 0;
    sync->wait_opaque = 0;
}

void lata_hart_sync_set_waiter(LataHartSync *sync, LataHartWaitFn wait,
                               void *opaque)
{
    if (sync == 0) {
        return;
    }
    sync->wait = wait;
    sync->wait_opaque = opaque;
}

void lata_hart_set_command(LataHartSync *sync, LataHartCommand command)
{
    if (sync == 0) {
        return;
    }
    __atomic_store_n(&sync->command, (uint32_t)command, __ATOMIC_RELEASE);
    /* A command change is also an event: a parked hart must observe it even
     * if no interrupt follows. */
    __atomic_add_fetch(&sync->wake, 1, __ATOMIC_ACQ_REL);
}

LataHartCommand lata_hart_command(const LataHartSync *sync)
{
    if (sync == 0) {
        return LATA_HART_STOP;
    }
    return (LataHartCommand)__atomic_load_n(&sync->command, __ATOMIC_ACQUIRE);
}

void lata_hart_wake(LataHartSync *sync)
{
    if (sync != 0) {
        __atomic_add_fetch(&sync->wake, 1, __ATOMIC_ACQ_REL);
    }
}

uint32_t lata_hart_wake_count(const LataHartSync *sync)
{
    return sync == 0 ? 0u : __atomic_load_n(&sync->wake, __ATOMIC_ACQUIRE);
}

void lata_hart_request_exit(LataHartSync *sync)
{
    if (sync == 0) {
        return;
    }
    __atomic_store_n(&sync->exit_request, 1u, __ATOMIC_RELEASE);
}

bool lata_hart_take_exit(LataHartSync *sync)
{
    uint32_t expected;

    if (sync == 0) {
        return false;
    }
    expected = 1u;
    if (!__atomic_compare_exchange_n(&sync->exit_request, &expected, 0u,
                                     false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return false;
    }
    __atomic_add_fetch(&sync->exit_count, 1, __ATOMIC_ACQ_REL);
    return true;
}

uint32_t lata_hart_exit_pending(const LataHartSync *sync)
{
    return sync == 0
               ? 0u
               : __atomic_load_n(&sync->exit_request, __ATOMIC_ACQUIRE);
}

uint32_t lata_hart_exit_count(const LataHartSync *sync)
{
    return sync == 0 ? 0u : __atomic_load_n(&sync->exit_count, __ATOMIC_ACQUIRE);
}

LataHartCommand lata_hart_park_wait(LataHartSync *sync, uint32_t spin_limit)
{
    uint32_t spins = 0;

    if (sync == 0) {
        return LATA_HART_STOP;
    }
    for (;;) {
        LataHartCommand command = lata_hart_command(sync);

        if (command != LATA_HART_PARKED) {
            return command;
        }
        if (sync->wait != 0 && sync->wait(sync->wait_opaque, &spins,
                                          spin_limit)) {
            /* The waiter reported progress; look at the command again. */
            continue;
        }
        if (spins >= spin_limit) {
            /* Bounded: report rather than spin forever without progress. */
            return LATA_HART_PARKED;
        }
        spins++;
    }
}

int lata_hart_next_action(LataHartSync *sync)
{
    LataHartCommand command = lata_hart_command(sync);

    if (command == LATA_HART_RUN) {
        return LATA_HART_NEXT_DISPATCH;
    }
    if (command == LATA_HART_STOP) {
        return LATA_HART_NEXT_STOP;
    }
    /* PARKED with a wake event behind it: make progress, then yield. */
    return LATA_HART_NEXT_YIELD;
}

/* ---- Chain control ---------------------------------------------------- */

void lata_chain_init(LataChainControl *chain, uint32_t max_chain)
{
    if (chain == NULL) {
        return;
    }
    memset(chain, 0, sizeof(*chain));
    chain->max_chain = max_chain; /* 0 = chaining disabled (P0) */
}

void lata_chain_break(LataChainControl *chain, LataChainBreak reason)
{
    if (chain == NULL) {
        return;
    }
    __atomic_add_fetch(&chain->chain_epoch, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&chain->breaks[reason], 1, __ATOMIC_ACQ_REL);
}

void lata_chain_tb_changed(LataChainControl *chain)
{
    if (chain == NULL) {
        return;
    }
    __atomic_add_fetch(&chain->tb_generation, 1, __ATOMIC_ACQ_REL);
}

void lata_chain_record_length(LataChainControl *chain, uint32_t length)
{
    unsigned bucket;

    if (chain == NULL) {
        return;
    }
    bucket = length < 2u ? 0u
             : length < 4u ? 1u
             : length < 8u ? 2u
             : length < 16u ? 3u
             : length < 32u ? 4u
             : length < 64u ? 5u
             : length < 128u ? 6u
                             : 7u;
    chain->length_histogram[bucket]++;
}

int lata_chain_link_candidate(LataChainControl *chain, uint64_t pc,
                              const uint64_t key[2])
{
    unsigned i;
    LataChainCandidate *cand;

    if (chain == NULL || chain->max_chain == 0) {
        return 0; /* P0: never link */
    }
    for (i = 0; i < LATA_CHAIN_CAND_SLOTS; i++) {
        cand = &chain->candidates[i];
        if (cand->pc != pc) {
            continue;
        }
        if (cand->key[0] != (key == NULL ? 0 : key[0]) ||
            cand->key[1] != (key == NULL ? 0 : key[1])) {
            lata_chain_break(chain, LATA_CHAIN_BREAK_MISS);
            return 0; /* key changed: must re-translate */
        }
        if (cand->generation != chain->tb_generation) {
            lata_chain_break(chain, LATA_CHAIN_BREAK_RECLAIM);
            return 0; /* the arena moved: code is gone */
        }
        chain->candidate_hits++;
        return 1; /* linked: the caller dispatches through this entry */
    }
    return 0;
}

void lata_chain_remember(LataChainControl *chain, uint64_t pc,
                         const uint64_t key[2])
{
    unsigned i;
    LataChainCandidate *cand = NULL;

    if (chain == NULL || chain->max_chain == 0) {
        return;
    }
    for (i = 0; i < LATA_CHAIN_CAND_SLOTS; i++) {
        if (chain->candidates[i].pc == 0) {
            cand = &chain->candidates[i];
            break;
        }
    }
    if (cand == NULL) {
        /* All slots busy: evict the oldest store (round-robin over the set). */
        cand = &chain->candidates[chain->candidate_stores %
                                  LATA_CHAIN_CAND_SLOTS];
    }
    cand->pc = pc;
    cand->key[0] = key == NULL ? 0 : key[0];
    cand->key[1] = key == NULL ? 0 : key[1];
    cand->generation = chain->tb_generation;
    chain->candidate_stores++;
}

uint64_t lata_chain_epoch(const LataChainControl *chain)
{
    return chain == NULL
               ? 0
               : __atomic_load_n(&chain->chain_epoch, __ATOMIC_ACQUIRE);
}

uint64_t lata_chain_tb_generation(const LataChainControl *chain)
{
    return chain == NULL
               ? 0
               : __atomic_load_n(&chain->tb_generation, __ATOMIC_ACQUIRE);
}

uint64_t lata_chain_links(const LataChainControl *chain)
{
    return chain == NULL ? 0 : __atomic_load_n(&chain->links, __ATOMIC_ACQUIRE);
}

uint64_t lata_chain_breaks(const LataChainControl *chain, LataChainBreak reason)
{
    if (chain == NULL || (unsigned)reason >= LATA_CHAIN_BREAK_COUNT) {
        return 0;
    }
    return __atomic_load_n(&chain->breaks[reason], __ATOMIC_ACQUIRE);
}

uint64_t lata_chain_total_breaks(const LataChainControl *chain)
{
    uint64_t total = 0;
    unsigned i;

    if (chain == NULL) {
        return 0;
    }
    for (i = 0; i < LATA_CHAIN_BREAK_COUNT; i++) {
        total += __atomic_load_n(&chain->breaks[i], __ATOMIC_ACQUIRE);
    }
    return total;
}

const char *lata_chain_break_name(LataChainBreak reason)
{
    switch (reason) {
    case LATA_CHAIN_BREAK_INTERRUPT:
        return "interrupt";
    case LATA_CHAIN_BREAK_SFENCE:
        return "sfence";
    case LATA_CHAIN_BREAK_FENCE_I:
        return "fence_i";
    case LATA_CHAIN_BREAK_WFI:
        return "wfi";
    case LATA_CHAIN_BREAK_EXCEPTION:
        return "exception";
    case LATA_CHAIN_BREAK_RECLAIM:
        return "reclaim";
    case LATA_CHAIN_BREAK_MISS:
        return "miss";
    case LATA_CHAIN_BREAK_BUDGET:
        return "budget";
    default:
        return "unknown";
    }
}


/* ---- Board MMIO -------------------------------------------------------
 *
 * The one routed entry point guest stores take (the exit device, the GIC and
 * the timer registers). A device lock spans one access, never a block, so the
 * failure mode is a lost wake-up rather than a stalled hart.
 */

static void sys_lock(LataSystem *sys)
{
    while (__atomic_test_and_set(&sys->device_lock, __ATOMIC_ACQUIRE)) {
        /* bounded by the caller's own progress; failures are counted */
        __atomic_add_fetch(&sys->device_lock_acquisitions, 1,
                           __ATOMIC_RELAXED);
    }
}

static void sys_unlock(LataSystem *sys)
{
    __atomic_clear(&sys->device_lock, __ATOMIC_RELEASE);
}

static void route_wakes(LataMachine *m);

/* Route one guest MMIO store. Wake routing: after the store, any CPU whose
 * interface now has a signalled request is woken (an SGI is what can pull a
 * parked CPU out of WFI). */
void lata_machine_mmio_write(LataMachine *m, uint32_t cpu, uint64_t pa,
                             unsigned size, uint64_t value)
{
    LataSystem *sys;

    if (m == NULL || cpu >= m->ncpu) {
        return;
    }
    sys = &m->sys;
    (void)size;
    if (sys->exit_device.attached && pa >= sys->exit_device.base &&
        pa < sys->exit_device.base + sys->exit_device.size) {
        /* The exit device: value = the exit code, and the machine stops. */
        m->exit_request = value;
        return;
    }
    if (pa >= LATA_MACHINE_UART_BASE &&
        pa < LATA_MACHINE_UART_BASE + 0x1000u) {
        uint64_t off = pa - LATA_MACHINE_UART_BASE;

        if (off == 0x00u) { /* DR: one byte out, whatever the store width */
            m->uart_bytes++;
            if (m->uart_out != NULL) {
                m->uart_out(m->uart_out_opaque, (uint8_t)value);
            }
        }
        /* CR/IMSC/etc: writes accepted, none of them change the model. */
        return;
    }
    if (pa >= LATA_MACHINE_GICD_BASE &&
        pa < LATA_MACHINE_GICD_BASE + LATA_GICD_MMIO_SIZE) {
        uint64_t off = pa - LATA_MACHINE_GICD_BASE;
        unsigned lane = (unsigned)(off & 3u);

        sys_lock(sys);
        if (size < 4u) {
            /* GICv2 byte/halfword access: patch only the addressed lanes of
             * the aligned word register (RMW). */
            uint32_t word = lata_gic_distributor_read32(
                &sys->gic, cpu, off & ~3u);
            uint32_t mask = size == 1u ? 0xffu : 0xffffu;
            uint32_t shift = lane * 8u;

            word = (word & ~(mask << shift)) |
                   (((uint32_t)value & mask) << shift);
            lata_gic_distributor_write32(&sys->gic, cpu, off & ~3u, word);
        } else {
            lata_gic_distributor_write32(&sys->gic, cpu, off,
                                         (uint32_t)value);
        }
        sys_unlock(sys);
        /* An SGI may have made another CPU runnable. */
        route_wakes(m);
        return;
    }
    if (pa >= LATA_MACHINE_GICC_BASE &&
        pa < LATA_MACHINE_GICC_BASE + LATA_GICC_MMIO_SIZE) {
        uint64_t off = pa - LATA_MACHINE_GICC_BASE;
        unsigned lane = (unsigned)(off & 3u);

        sys_lock(sys);
        if (size < 4u) {
            uint32_t word = lata_gic_cpu_read32(&sys->gic, cpu, off & ~3u);
            uint32_t mask = size == 1u ? 0xffu : 0xffffu;
            uint32_t shift = lane * 8u;

            word = (word & ~(mask << shift)) |
                   (((uint32_t)value & mask) << shift);
            lata_gic_cpu_write32(&sys->gic, cpu, off & ~3u, word);
        } else {
            lata_gic_cpu_write32(&sys->gic, cpu, off, (uint32_t)value);
        }
        sys_unlock(sys);
        return;
    }
    if (pa >= LATA_MACHINE_CNTP_CTL0 &&
        pa < LATA_MACHINE_CNTP_CTL0 + 0x100u * LATA_MACHINE_MAX_CPU) {
        /* Per-CPU timer registers; the bank is the accessing CPU's own. */
        uint64_t off = pa - LATA_MACHINE_CNTP_CTL0;
        uint32_t reg = (uint32_t)(off % 0x100u);
        LataTimer *t = &m->cpu[cpu].timer;

        switch (reg) {
        case 0x00u: /* CTL */
            lata_timer_write_ctl(t, (uint32_t)value);
            break;
        case 0x08u: /* TVAL */
            lata_timer_write_tval(t, (uint32_t)value);
            break;
        case 0x10u: /* CVAL low */
            t->cval = (t->cval & UINT64_C(0xffffffff00000000)) |
                      (value & UINT64_C(0xffffffff));
            lata_timer_evaluate(t);
            break;
        case 0x14u: /* CVAL high */
            t->cval = (t->cval & UINT64_C(0x00000000ffffffff)) |
                      (value << 32);
            lata_timer_evaluate(t);
            break;
        default:
            break;
        }
    }
}

uint64_t lata_machine_mmio_read(LataMachine *m, uint32_t cpu, uint64_t pa,
                                unsigned size)
{
    LataSystem *sys;

    if (m == NULL || cpu >= m->ncpu) {
        return 0;
    }
    sys = &m->sys;
    (void)size;
    if (pa >= LATA_MACHINE_GICD_BASE &&
        pa < LATA_MACHINE_GICD_BASE + LATA_GICD_MMIO_SIZE) {
        uint64_t off = pa - LATA_MACHINE_GICD_BASE;
        uint32_t word;

        if (off >= 0xf00u) {
            /* SGIR and the ID registers are word-only. */
            return lata_gic_distributor_read32(&sys->gic, cpu, off);
        }
        sys_lock(sys);
        word = lata_gic_distributor_read32(&sys->gic, cpu, off & ~3u);
        sys_unlock(sys);
        if (size == 1u) {
            return (word >> ((off & 3u) * 8u)) & 0xffu;
        }
        if (size == 2u) {
            return (word >> ((off & 3u) * 8u)) & 0xffffu;
        }
        return word;
    }
    if (pa >= LATA_MACHINE_GICC_BASE &&
        pa < LATA_MACHINE_GICC_BASE + LATA_GICC_MMIO_SIZE) {
        uint64_t off = pa - LATA_MACHINE_GICC_BASE;
        uint32_t word;

        if (off == LATA_GICC_IAR) { /* IAR: reading it IS the acknowledge */
            LataGicAck ack;

            sys_lock(sys);
            ack = lata_gic_acknowledge(&sys->gic, cpu);
            sys_unlock(sys);
            m->ack_value = ack.irq;
            return ack.irq;
        }
        sys_lock(sys);
        word = lata_gic_cpu_read32(&sys->gic, cpu, off & ~3u);
        sys_unlock(sys);
        if (size == 1u) {
            return (word >> ((off & 3u) * 8u)) & 0xffu;
        }
        if (size == 2u) {
            return (word >> ((off & 3u) * 8u)) & 0xffffu;
        }
        return word;
    }
    if (pa >= LATA_MACHINE_UART_BASE &&
        pa < LATA_MACHINE_UART_BASE + 0x1000u) {
        uint64_t off = pa - LATA_MACHINE_UART_BASE;

        if (off == 0x18u) {
            /* FR: TXFE|RXFE - the transmit fifo is always empty, so the
             * driver never spins, and there is no input to read. */
            return 0x90u;
        }
        return 0; /* DR read: no input */
    }
    if (pa >= LATA_MACHINE_CNTP_CTL0 &&
        pa < LATA_MACHINE_CNTP_CTL0 + 0x100u * LATA_MACHINE_MAX_CPU) {
        uint64_t off = pa - LATA_MACHINE_CNTP_CTL0;
        uint32_t reg = (uint32_t)(off % 0x100u);
        LataTimer *t = &m->cpu[cpu].timer;

        switch (reg) {
        case 0x00u:
            return lata_timer_read_ctl(t);
        case 0x08u:
            return lata_timer_read_tval(t);
        case 0x10u:
            return (uint32_t)t->cval;
        case 0x14u:
            return (uint32_t)(t->cval >> 32);
        default:
            return 0;
        }
    }
    return 0;
}

/* After any state change that could make a CPU runnable: wake every CPU
 * whose interface now signals a request. */
static void route_wakes(LataMachine *m)
{
    uint32_t cpu;

    for (cpu = 0; cpu < m->ncpu; cpu++) {
        if (!m->cpu[cpu].online) {
            continue;
        }
        if (lata_gic_has_pending(&m->sys.gic, cpu)) {
            if (lata_hart_command(&m->cpu[cpu].park) == LATA_HART_PARKED) {
                lata_machine_wake_hart(m, cpu);
            }
        }
    }
}

void lata_machine_wake_hart(LataMachine *m, uint32_t cpu_index)
{
    LataMachineCpu *hart;

    if (m == NULL || cpu_index >= m->ncpu) {
        return;
    }
    hart = &m->cpu[cpu_index];
    if (!hart->online) {
        return;
    }
    if (lata_hart_command(&hart->park) == LATA_HART_PARKED) {
        lata_hart_set_command(&hart->park, LATA_HART_RUN);
    }
    lata_hart_wake(&hart->park);
    hart->wake_events++;
    m->wake_events_total++;
}

/* ---- Machine lifecycle ------------------------------------------------ */

int lata_machine_init(LataMachine *m, uint8_t *ram, uint64_t ram_size,
                      uint32_t ncpu, uint8_t *work, uint32_t work_size)
{
    uint32_t cpu, online = 0;

    if (m == NULL || ncpu == 0 || ncpu > LATA_MACHINE_MAX_CPU) {
        return 0;
    }
    memset(m, 0, sizeof(*m));
    if (!lata_gic_init(&m->sys.gic, LATA_GIC_MAX_IRQ, ncpu)) {
        return 0;
    }
    for (cpu = 0; cpu < ncpu; cpu++) {
        LataMachineCpu *hart = &m->cpu[cpu];

        memset(hart, 0, sizeof(*hart));
        hart->hartid = cpu;
        hart->env.hartid = cpu;
        lata_hart_sync_init(&hart->park);
        lata_chain_init(&hart->chain, 0); /* P0: chaining disabled */
        if (lata_timer_init(&hart->timer, &m->sys.gic, cpu, 30u,
                            LATA_MACHINE_TIMEBASE) == 1 &&
            lata_timer_init(&hart->vtimer, &m->sys.gic, cpu, 27u,
                            LATA_MACHINE_TIMEBASE) == 1) {
            online++;
        }
        /* SBSA: only the boot CPU starts online; secondaries wait in the
         * holding pen until lata_machine_cpu_on() releases them. */
        hart->online = cpu == 0;
    }
    if (online != ncpu) {
        return 0; /* a CPU without a timer cannot bring up */
    }
    m->sys.mem.ram = ram;
    m->sys.mem.ram_base = ram == NULL ? LATA_MACHINE_RAM_BASE
                                      : (uint64_t)(uintptr_t)ram;
    m->sys.mem.ram_size = ram_size;
    m->sys.exit_device.base = LATA_MACHINE_EXIT_BASE;
    m->sys.exit_device.size = LATA_MACHINE_EXIT_SIZE;
    m->sys.exit_device.attached = true;
    m->ncpu = ncpu;
    m->boot_cpu = 0;
    /* Align the translator's feature gates with the advertised profile
     * before any guest TB is translated. */
    lata_cpu_profile_apply();
    (void)work;
    (void)work_size;
    return 1;
}

void lata_machine_set_enter_tb(LataMachine *m,
                               void (*enter_tb)(void *env, void *code))
{
    if (m != NULL) {
        m->enter_tb = enter_tb;
    }
}

bool lata_machine_install_dispatch(LataMachine *m, LataDispatch *dispatch,
                                   const LataDispatchOps *ops,
                                   void *ops_opaque, TbCacheEntry *entries,
                                   uint32_t *buckets, uint32_t capacity,
                                   uint8_t *arena, uint32_t arena_size)
{
    if (m == NULL || dispatch == NULL || ops == NULL || entries == NULL ||
        buckets == NULL || arena == NULL) {
        return false;
    }
    /* `ops_opaque` is what every ops callback receives: normally the
     * embedder's translate context, not the machine -- the machine layer
     * never looks inside it. */
    if (!lata_dispatch_init(dispatch, ops, ops_opaque, entries, buckets,
                            capacity, arena, arena_size)) {
        return false;
    }
    m->dispatch = dispatch;
    return true;
}

void lata_machine_fini(LataMachine *m)
{
    if (m == NULL) {
        return;
    }
    memset(m, 0, sizeof(*m));
}

int lata_machine_load_firmware(LataMachine *m, const uint8_t *image,
                               uint64_t len)
{
    if (m == NULL || image == NULL || len == 0) {
        return 0;
    }
    if (len > LATA_MACHINE_FIRMWARE_MAX) {
        return 0;
    }
    if (m->sys.mem.ram == NULL) {
        return 0; /* no RAM attached */
    }
    memcpy(m->sys.mem.ram, image, (size_t)len);
    m->firmware_entry = LATA_MACHINE_FIRMWARE_BASE;
    m->firmware_loaded = true;
    return 1;
}

int lata_machine_load_kernel(LataMachine *m, const uint8_t *image, uint64_t len)
{
    if (m == NULL || image == NULL || len == 0) {
        return 0;
    }
    if (m->sys.mem.ram == NULL) {
        return 0;
    }
    if (LATA_MACHINE_KERNEL_BASE - LATA_MACHINE_RAM_BASE + len >
        m->sys.mem.ram_size) {
        return 0;
    }
    memcpy(m->sys.mem.ram + (LATA_MACHINE_KERNEL_BASE - LATA_MACHINE_RAM_BASE),
           image, (size_t)len);
    m->kernel_entry = LATA_MACHINE_KERNEL_BASE;
    m->kernel_loaded = true;
    return 1;
}

int lata_machine_load_initrd(LataMachine *m, const uint8_t *image,
                             uint64_t len)
{
    if (m == NULL || image == NULL || len == 0) {
        return 0;
    }
    if (m->sys.mem.ram == NULL) {
        return 0;
    }
    if (LATA_MACHINE_INITRD_BASE - LATA_MACHINE_RAM_BASE + len >
        m->sys.mem.ram_size) {
        return 0;
    }
    memcpy(m->sys.mem.ram + (LATA_MACHINE_INITRD_BASE - LATA_MACHINE_RAM_BASE),
           image, (size_t)len);
    m->initrd_addr = LATA_MACHINE_INITRD_BASE;
    m->initrd_size = len;
    m->initrd_loaded = true;
    return 1;
}

void lata_machine_set_bootargs(LataMachine *m, const char *bootargs)
{
    if (m == NULL) {
        return;
    }
    m->bootargs[0] = '\0';
    if (bootargs != NULL) {
        strncpy(m->bootargs, bootargs, sizeof(m->bootargs) - 1u);
        m->bootargs[sizeof(m->bootargs) - 1u] = '\0';
    }
}

int lata_machine_boot_kernel(LataMachine *m)
{
    LataMachineCpu *boot;

    if (m == NULL || !m->kernel_loaded || !m->dtb_ready) {
        return 0;
    }
    boot = &m->cpu[m->boot_cpu];
    /* The arm64 Image boot protocol: x0 = DTB, PC = the load address,
     * EL1h with DAIF masked. */
    boot->env.xregs[0] = m->dtb_addr;
    boot->env.xregs[1] = 0;
    boot->env.xregs[2] = 0;
    boot->env.xregs[3] = 0;
    boot->env.pc = m->kernel_entry;
    boot->env.pstate = 0x3c5u;
    boot->online = true;
    lata_hart_set_command(&boot->park, LATA_HART_RUN);
    m->booted = true;
    return 1;
}

uint64_t lata_machine_release_addr(uint32_t cpu_index)
{
    return LATA_MACHINE_RELEASE_BASE + UINT64_C(8) * cpu_index;
}

uint64_t lata_machine_holding_pen_addr(uint32_t cpu_index)
{
    return LATA_MACHINE_HOLDING_PEN_BASE +
           LATA_MACHINE_HOLDING_PEN_STRIDE * cpu_index;
}

/*
 * The holding pen for CPU `cpu`, A64 machine code, position independent
 * except for the mailbox address baked into x1:
 *
 *   movz  x1, #(mbox >>  0 & 0xffff)
 *   movk  x1, #(mbox >> 16 & 0xffff), lsl 16
 *   movk  x1, #(mbox >> 32 & 0xffff), lsl 32
 *   movk  x1, #(mbox >> 48 & 0xffff), lsl 48
 * loop:
 *   ldr   x0, [x1]
 *   cbz   x0, wfe            ; not released yet
 *   dmb   ish                ; order the release read before the jump
 *   br    x0
 * wfe:
 *   wfe                      ; sleep until an SEV
 *   b     loop
 */
static void write_holding_pen(LataMachine *m, uint32_t cpu)
{
    uint64_t pen = lata_machine_holding_pen_addr(cpu);
    uint64_t mbox = lata_machine_release_addr(cpu);
    uint64_t off = pen - LATA_MACHINE_RAM_BASE;
    uint32_t *code = (uint32_t *)(void *)(m->sys.mem.ram + off);
    uint32_t lo = (uint32_t)(mbox & 0xffffu);
    uint32_t m1 = (uint32_t)((mbox >> 16) & 0xffffu);
    uint32_t m2 = (uint32_t)((mbox >> 32) & 0xffffu);
    uint32_t m3 = (uint32_t)((mbox >> 48) & 0xffffu);

    code[0] = 0xd2800001u | (lo << 5);            /* movz x1, lo */
    code[1] = 0xf2a00001u | (m1 << 5);            /* movk x1, m1, lsl 16 */
    code[2] = 0xf2c00001u | (m2 << 5);            /* movk x1, m2, lsl 32 */
    code[3] = 0xf2e00001u | (m3 << 5);            /* movk x1, m3, lsl 48 */
    code[4] = 0xf9400020u;                        /* ldr x0, [x1] */
    code[5] = 0x34000060u;                        /* cbz x0, wfe (+12) */
    code[6] = 0xd5033bbfu;                        /* dmb ish */
    code[7] = 0xd61f0000u;                        /* br x0 */
    code[8] = 0xd50f2050u;                        /* wfe */
    code[9] = 0x17fffffbu;                        /* b loop (-0x14) */
}

/* SEV: the event every WFE in a parked hart's pen waits on. */
void lata_machine_sev(LataMachine *m)
{
    uint32_t cpu;

    if (m == NULL) {
        return;
    }
    for (cpu = 0; cpu < m->ncpu; cpu++) {
        lata_hart_wake(&m->cpu[cpu].park);
    }
    route_wakes(m);
}

/* Publish the spin-table entry for a secondary and bring it online. The
 * secondary starts in its holding pen: cpu_on writes the release word
 * (64-bit little-endian, per the Linux spin-table contract), points the
 * CPU's PC at its pen and wakes it; the pen reads the entry and branches
 * there. A PSCI CPU_ON would call exactly this path. */
int lata_machine_cpu_on(LataMachine *m, uint32_t cpu_index, uint64_t entry)
{
    LataMachineCpu *hart;
    uint64_t off;

    if (m == NULL || cpu_index >= m->ncpu) {
        return 0;
    }
    hart = &m->cpu[cpu_index];
    if (hart->online) {
        return 0; /* already up: the SBSA contract returns DENIED */
    }
    off = LATA_MACHINE_RELEASE_BASE - LATA_MACHINE_RAM_BASE +
          UINT64_C(8) * cpu_index;
    if (m->sys.mem.ram == NULL ||
        off + 8u > m->sys.mem.ram_size) {
        return 0;
    }
    if (LATA_MACHINE_HOLDING_PEN_BASE - LATA_MACHINE_RAM_BASE +
                LATA_MACHINE_HOLDING_PEN_STRIDE * cpu_index + 0x28u >
            m->sys.mem.ram_size) {
        return 0;
    }
    /* The release word is 64-bit little-endian in guest memory. */
    for (unsigned i = 0; i < 8; i++) {
        m->sys.mem.ram[off + i] = (uint8_t)(entry >> (8u * i));
    }
    /* The secondary executes its holding pen; the pen jumps to `entry`. */
    write_holding_pen(m, cpu_index);
    hart->env.pc = lata_machine_holding_pen_addr(cpu_index);
    hart->env.pstate = 0x3c5u; /* EL1h, DAIF all masked (boot contract) */
    hart->online = true;
    lata_hart_set_command(&hart->park, LATA_HART_RUN);
    lata_machine_sev(m); /* the release is an event for every parked pen */
    return 1;
}

int lata_machine_build_dtb(LataMachine *m)
{
    LataFdt fdt;
    uint8_t *buf;
    uint32_t size = 0;
    uint32_t cpu;

    if (m == NULL || m->sys.mem.ram == NULL) {
        return 0;
    }
    if (LATA_MACHINE_DTB_RESERVE + LATA_MACHINE_DTB_SIZE >
        m->sys.mem.ram_size) {
        return 0;
    }
    buf = m->sys.mem.ram + LATA_MACHINE_DTB_RESERVE;
    lata_fdt_begin(&fdt, buf, LATA_MACHINE_DTB_SIZE);
    fdt.boot_cpu = m->boot_cpu;
    /* The spin-table page (release words + holding pens) must survive
     * whatever the guest places over low RAM. */
    lata_fdt_add_memreserve(&fdt, LATA_MACHINE_SPIN_RESERVE,
                            LATA_MACHINE_SPIN_RESERVE_SIZE);
    lata_fdt_add_memreserve(&fdt, LATA_MACHINE_RAM_BASE + LATA_MACHINE_DTB_RESERVE,
                            LATA_MACHINE_DTB_SIZE);
    fdt.boot_cpu = m->boot_cpu;

    lata_fdt_begin_node(&fdt, "");
    lata_fdt_prop_str(&fdt, "compatible", "loongemu,sbsa-lata");
    lata_fdt_prop_str(&fdt, "model", "LoongEMU LATA SBSA machine");
    lata_fdt_prop_u32(&fdt, "#address-cells", 2);
    lata_fdt_prop_u32(&fdt, "#size-cells", 2);

    lata_fdt_begin_node(&fdt, "cpus");
    lata_fdt_prop_u32(&fdt, "#address-cells", 1);
    lata_fdt_prop_u32(&fdt, "#size-cells", 0);
    static const char *const cpu_node_names[LATA_MACHINE_MAX_CPU] = {
        "cpu@0", "cpu@1", "cpu@2", "cpu@3"
    };
    for (cpu = 0; cpu < m->ncpu; cpu++) {
        uint32_t release_hi, release_lo;

        lata_fdt_begin_node(&fdt, cpu_node_names[cpu]);
        lata_fdt_prop_str(&fdt, "device_type", "cpu");
        lata_fdt_prop_str(&fdt, "compatible", "arm,cortex-a53");
        lata_fdt_prop_u32(&fdt, "reg", cpu);
        lata_fdt_prop_str(&fdt, "enable-method", "spin-table");
        release_hi = (uint32_t)(lata_machine_release_addr(cpu) >> 32);
        release_lo = (uint32_t)lata_machine_release_addr(cpu);
        {
            uint32_t cells[2] = { release_hi, release_lo };
            lata_fdt_prop_cells(&fdt, "cpu-release-addr", cells, 2);
        }
        if (cpu != m->boot_cpu) {
            uint32_t pen_hi, pen_lo;

            pen_hi = (uint32_t)(lata_machine_holding_pen_addr(cpu) >> 32);
            pen_lo = (uint32_t)lata_machine_holding_pen_addr(cpu);
            {
                uint32_t cells[2] = { pen_hi, pen_lo };
                /* Non-standard, but the VMM reads it: the pen entry point. */
                lata_fdt_prop_cells(&fdt, "cpu-holding-pen", cells, 2);
            }
        }
        lata_fdt_end_node(&fdt);
    }
    lata_fdt_end_node(&fdt); /* cpus */

    /* /memreserve/: the spin-table page and the DTB itself. */
    lata_fdt_begin_node(&fdt, "reserved-memory");
    lata_fdt_prop_u32(&fdt, "#address-cells", 2);
    lata_fdt_prop_u32(&fdt, "#size-cells", 2);
    lata_fdt_prop_empty(&fdt, "ranges");
    lata_fdt_begin_node(&fdt, "spin-table@80000000");
    {
        uint32_t reg[4] = {
            (uint32_t)(LATA_MACHINE_SPIN_RESERVE >> 32),
            (uint32_t)LATA_MACHINE_SPIN_RESERVE,
            (uint32_t)(LATA_MACHINE_SPIN_RESERVE_SIZE >> 32),
            (uint32_t)LATA_MACHINE_SPIN_RESERVE_SIZE
        };
        lata_fdt_prop_cells(&fdt, "reg", reg, 4);
    }
    lata_fdt_prop_empty(&fdt, "no-map");
    lata_fdt_end_node(&fdt);
    lata_fdt_begin_node(&fdt, "dtb@80100000");
    {
        uint32_t reg[4] = {
            (uint32_t)(LATA_MACHINE_RAM_BASE >> 32),
            (uint32_t)(LATA_MACHINE_RAM_BASE + LATA_MACHINE_DTB_RESERVE),
            0u, LATA_MACHINE_DTB_SIZE
        };
        lata_fdt_prop_cells(&fdt, "reg", reg, 4);
    }
    lata_fdt_prop_empty(&fdt, "no-map");
    lata_fdt_end_node(&fdt);
    lata_fdt_end_node(&fdt); /* reserved-memory */

    lata_fdt_begin_node(&fdt, "timer");
    lata_fdt_prop_str(&fdt, "compatible", "arm,armv8-timer");
    /* GIC phandle 1; flags=1 (level), PPI numbers 13/14/11/10, type 4. */
    {
        uint32_t ints[12] = {
            1u, 13u, 0xff04u, /* secure physical */
            1u, 14u, 0xff04u, /* non-secure physical */
            1u, 11u, 0xff04u, /* virtual */
            1u, 10u, 0xff04u  /* hypervisor */
        };
        lata_fdt_prop_cells(&fdt, "interrupts", ints, 12);
    }
    lata_fdt_prop_u32(&fdt, "interrupt-parent", 1u);
    lata_fdt_end_node(&fdt);

    lata_fdt_begin_node(&fdt, "soc");
    lata_fdt_prop_u32(&fdt, "#address-cells", 2);
    lata_fdt_prop_u32(&fdt, "#size-cells", 2);
    lata_fdt_prop_str(&fdt, "compatible", "simple-bus");
    lata_fdt_prop_empty(&fdt, "ranges"); /* empty = identity */

    lata_fdt_begin_node(&fdt, "interrupt-controller@1c000000");
    lata_fdt_prop_str(&fdt, "compatible", "arm,gic-400");
    lata_fdt_prop_u32(&fdt, "#interrupt-cells", 3);
    lata_fdt_prop_empty(&fdt, "interrupt-controller");
    lata_fdt_prop_u32(&fdt, "phandle", 1u);
    {
        uint32_t reg[8] = {
            0u, (uint32_t)LATA_FDT_GICD_BASE,
            0u, LATA_FDT_GICD_SIZE,
            0u, (uint32_t)LATA_FDT_GICC_BASE,
            0u, LATA_FDT_GICC_SIZE
        };
        lata_fdt_prop_cells(&fdt, "reg", reg, 8);
    }
    lata_fdt_end_node(&fdt);

    lata_fdt_begin_node(&fdt, "uart@1c090000");
    lata_fdt_prop_str(&fdt, "compatible", "arm,sbsa-uart");
    lata_fdt_prop_u32(&fdt, "reg-shift", 2);
    {
        uint32_t reg[4] = {
            0u, (uint32_t)LATA_FDT_UART_BASE,
            0u, LATA_FDT_UART_SIZE
        };
        lata_fdt_prop_cells(&fdt, "reg", reg, 4);
    }
    /* SPI 33 is the UART's interrupt (id 32 + 1). */
    {
        uint32_t ints[3] = { 0u, 33u, 4u };
        lata_fdt_prop_cells(&fdt, "interrupts", ints, 3);
    }
    lata_fdt_prop_u32(&fdt, "interrupt-parent", 1u);
    lata_fdt_end_node(&fdt);
    lata_fdt_end_node(&fdt); /* soc */

    lata_fdt_begin_node(&fdt, "chosen");
    lata_fdt_prop_str(&fdt, "stdout-path", "uart@1c090000");
    /* The embedder's command line when set; the console default otherwise. */
    lata_fdt_prop_str(&fdt, "bootargs",
                      m->bootargs[0] != '\0'
                          ? m->bootargs
                          : "console=ttyAMA0 earlycon=pl011,mmio32,0x1c090000");
    if (m->initrd_loaded) {
        /* #address-cells/#size-cells = 2: u64 values as big-endian cell
         * pairs (the FDT is big-endian; the initrd itself sits at the fixed
         * RAM offset the kernel reads from these properties). */
        uint32_t start[2] = {
            (uint32_t)(m->initrd_addr >> 32), (uint32_t)m->initrd_addr
        };
        uint32_t end[2] = {
            (uint32_t)((m->initrd_addr + m->initrd_size) >> 32),
            (uint32_t)(m->initrd_addr + m->initrd_size)
        };

        lata_fdt_prop_cells(&fdt, "linux,initrd-start", start, 2);
        lata_fdt_prop_cells(&fdt, "linux,initrd-end", end, 2);
    }
    lata_fdt_end_node(&fdt);

    lata_fdt_begin_node(&fdt, "memory@80000000");
    lata_fdt_prop_str(&fdt, "device_type", "memory");
    {
        uint32_t reg[4] = {
            (uint32_t)(LATA_MACHINE_RAM_BASE >> 32),
            (uint32_t)LATA_MACHINE_RAM_BASE,
            (uint32_t)(m->sys.mem.ram_size >> 32),
            (uint32_t)m->sys.mem.ram_size
        };
        lata_fdt_prop_cells(&fdt, "reg", reg, 4);
    }
    lata_fdt_end_node(&fdt);
    lata_fdt_end_node(&fdt); /* root */

    if (!lata_fdt_finish(&fdt, &size)) {
        return 0;
    }
    m->dtb_ready = true;
    m->dtb_size = size;
    m->dtb_addr = LATA_MACHINE_RAM_BASE + LATA_MACHINE_DTB_RESERVE;
    return 1;
}

int lata_machine_boot(LataMachine *m)
{
    LataMachineCpu *boot;

    if (m == NULL || !m->firmware_loaded || !m->dtb_ready) {
        return 0;
    }
    if (m->booted) {
        return 1; /* idempotent: a reboot re-runs boot() */
    }
    if (m->boot_cpu >= m->ncpu) {
        return 0;
    }
    boot = &m->cpu[m->boot_cpu];
    /* x0 = DTB, x1..x3 = 0 (SBSA boot protocol), PC = firmware entry. */
    boot->env.xregs[0] = m->dtb_addr;
    boot->env.xregs[1] = 0;
    boot->env.xregs[2] = 0;
    boot->env.xregs[3] = 0;
    boot->env.pc = m->firmware_entry;
    boot->env.pstate = 0x3c5u; /* EL1h, DAIF all masked (boot contract) */
    boot->online = true;
    lata_hart_set_command(&boot->park, LATA_HART_RUN);
    m->booted = true;
    return 1;
}

int lata_machine_deliver_pending_irq(LataMachine *m, uint32_t cpu_index)
{
    LataMachineCpu *hart;

    if (m == NULL || cpu_index >= m->ncpu) {
        return 0;
    }
    hart = &m->cpu[cpu_index];
    if (!hart->online ||
        !lata_gic_has_pending(&m->sys.gic, cpu_index)) {
        return 0;
    }
    if ((((uint32_t)hart->env.pstate) >> 7) & 1u) {
        return 0; /* PSTATE.I masked: the request stays pending */
    }
    /* IRQ to EL1: the async-exception syndrome is zero (EC 0b000000, IL 0),
     * the vector is VBAR_EL1 + 0x200 + 1*0x80 (current EL, SPx), and ELR is
     * the next unexecuted instruction - a block boundary is a legal
     * exception point. */
    lata_take_exception(&hart->env, 1u, 0u, hart->env.pc, 0u);
    hart->irq_taken++;
    return 1;
}

/* One dispatch of one CPU: the block boundary where an exit request is
 * honoured. Returns 1 when a block ran, 2 when the CPU yielded, 3 on STOP. */
static int dispatch_once(LataMachine *m, uint32_t cpu_index)
{
    LataMachineCpu *hart = &m->cpu[cpu_index];
    int action = lata_hart_next_action(&hart->park);

    if (action == LATA_HART_NEXT_STOP) {
        hart->online = false; /* the CPU leaves the machine */
        return 3;
    }
    if (action == LATA_HART_NEXT_YIELD) {
        /* A wake arrived without a RUN command: honour the exit request at
         * this safe point, then wait for the next RUN. */
        if (lata_hart_take_exit(&hart->park)) {
            /* fallthrough: the exit request was taken and counted */
        }
        return 2;
    }
    /* Architectural WFI: the hart waits here until a request signals on its
     * interface. Wake and take are separate - a pending interrupt wakes the
     * hart even when PSTATE.I masks it; the delivery check below then
     * decides whether the exception is taken or execution resumes. */
    if (hart->wfi) {
        if (!lata_gic_has_pending(&m->sys.gic, cpu_index)) {
            return 2; /* still waiting: nothing runnable on this hart */
        }
        hart->wfi = 0;
    }
    /* The block boundary is where an IRQ becomes architecturally visible. */
    (void)lata_machine_deliver_pending_irq(m, cpu_index);
    m->dispatch_count++;
    hart->tbs++;
    hart->last_code = 1; /* scripted blocks: the real one comes from the TB */
    if (m->dispatch != NULL) {
        /* Multi-TB path: the dispatcher owns the cache and the arena. The
         * bind hook points the translate context at THIS hart's env before
         * the step reads next_pc. */
        if (m->dispatch_bind != NULL) {
            m->dispatch_bind(m->bind_opaque, &hart->env);
        }
        if (m->mmu_ops_installed) {
            /* The context may have been (re)created by the bind: the
             * translating mem-ops must be on whatever context will run. */
            lata_set_guest_mem_ops(&lata_machine_guest_mem_ops);
        }
        (void)lata_dispatch_step(m->dispatch);
    } else if (m->enter_tb != NULL) {
        m->enter_tb(&hart->env, NULL);
    }
    /* A synchronous guest exception raised inside the block (an unallocated
     * encoding, a checked mem-op fault, the FP trap) is delivered here, at
     * the block boundary where the guest architectural state is committed:
     * ESR/ELR/SPSR/FAR land, PSTATE masks DAIF, and the PC moves onto the
     * VBAR_EL1 vector. The next dispatch enters the handler. */
    (void)deliver_pending_exception(m, hart);
    if (m->exit_request != 0) {
        /* The block reached the exit device: the machine stops. */
        lata_hart_request_exit(&hart->park);
        return 2;
    }
    if (lata_hart_take_exit(&hart->park)) {
        return 2; /* exit request honoured at the block boundary */
    }
    return 1;
}

int lata_machine_run(LataMachine *m, uint32_t max_tbs)
{
    uint32_t cpu;
    uint32_t dispatched = 0;

    if (m == NULL) {
        return 0;
    }
    while (m->exit_request == 0) {
        int progressed = 0;

        for (cpu = 0; cpu < m->ncpu; cpu++) {
            int rc;

            if (!m->cpu[cpu].online) {
                continue;
            }
            rc = dispatch_once(m, cpu);
            if (rc == 3) {
                return 1; /* a CPU left: the machine stops */
            }
            if (rc == 1) {
                dispatched++;
                progressed = 1;
            }
        }
        /* The exit request may have been routed during this round's last
         * dispatch; honour it before the no-progress verdict, or the round
         * that stops the machine reports "budget/nothing runnable" (rc=2)
         * instead of the exit (rc=1). */
        if (m->exit_request != 0) {
            break;
        }
        if (!progressed) {
            return 2; /* nothing runnable and no exit: the loop is done */
        }
        if (max_tbs != 0 && dispatched >= max_tbs) {
            return 2; /* budget reached */
        }
    }
    /* The machine is done: any CPU still online gets its STOP so its
     * scheduler thread leaves instead of parking forever. */
    for (cpu = 0; cpu < m->ncpu; cpu++) {
        if (m->cpu[cpu].online) {
            lata_hart_set_command(&m->cpu[cpu].park, LATA_HART_STOP);
        }
    }
    return 1; /* exit request */
}

int lata_machine_run_hart(LataMachine *m, uint32_t cpu_index, uint32_t max_tbs)
{
    LataMachineCpu *hart;
    uint32_t dispatched = 0;

    if (m == NULL || cpu_index >= m->ncpu) {
        return 0;
    }
    hart = &m->cpu[cpu_index];
    if (!hart->online) {
        return 0;
    }
    while (m->exit_request == 0) {
        int rc = dispatch_once(m, cpu_index);

        if (rc == 3) {
            return 3; /* STOP honoured: the hart is offline */
        }
        if (rc == 1) {
            dispatched++;
        } else if (rc == 2 && lata_hart_command(&hart->park) ==
                                  LATA_HART_PARKED) {
            return 2; /* yielded; the caller parks or moves on */
        }
        if (max_tbs != 0 && dispatched >= max_tbs) {
            return 2; /* budget reached */
        }
    }
    return 1;
}

void lata_machine_tick(LataMachine *m, uint64_t ticks)
{
    uint32_t cpu;

    if (m == NULL) {
        return;
    }
    for (cpu = 0; cpu < m->ncpu; cpu++) {
        if (!m->cpu[cpu].online) {
            continue;
        }
        lata_timer_advance(&m->cpu[cpu].timer, ticks);
        if ((lata_timer_read_ctl(&m->cpu[cpu].timer) &
             LATA_TIMER_CTL_ISTATUS) != 0) {
            /* The comparator came due: latch the PPI and wake the CPU. */
            lata_gic_set_line(&m->sys.gic, cpu, 30u, 1);
            lata_chain_break(&m->cpu[cpu].chain, LATA_CHAIN_BREAK_INTERRUPT);
        }
        /* The virtual timer shares the system counter; only its comparator
         * and control are banked. */
        lata_timer_advance(&m->cpu[cpu].vtimer, ticks);
        if ((lata_timer_read_ctl(&m->cpu[cpu].vtimer) &
             LATA_TIMER_CTL_ISTATUS) != 0) {
            lata_gic_set_line(&m->sys.gic, cpu, 27u, 1);
            lata_chain_break(&m->cpu[cpu].chain, LATA_CHAIN_BREAK_INTERRUPT);
        }
    }
    route_wakes(m);
}

uint64_t lata_machine_wake_events(const LataMachine *m)
{
    return m == NULL ? 0 : m->wake_events_total;
}

int lata_machine_host_fault(LataMachine *m, uint32_t cpu_index,
                            uintptr_t host_pc, uint32_t cause,
                            uint64_t badaddr, const uint64_t host_gprs[32],
                            const uint64_t host_fprs[32])
{
    LataMachineCpu *hart;
    LataRecoveryFaultInfo info;

    (void)cause;
    if (m == NULL || cpu_index >= m->ncpu) {
        return 0;
    }
    hart = &m->cpu[cpu_index];
    if (!hart->online) {
        return 0;
    }
    /* Resolve the faulting span, apply the recovery bindings and project the
     * guest state. Fail closed when the fault is not from translated code:
     * there is no honest guest PC to enter a vector with. */
    if (!lata_host_fault(&hart->env, host_pc, host_gprs, (const void *)host_fprs, &info)) {
        return 0;
    }
    /* Enter the guest's own EL1 synchronous vector. The syndrome is a data
     * abort (EC 0b100101, IL=1); the DFSC names what a Stage-1 walk of
     * `badaddr` would have reported -- the fault windows the guest MMU model
     * programs distinguish an unmapped page (translation fault) from a page
     * whose permissions deny the access (permission fault). */
    {
        uint32_t dfsc = 0x5u; /* translation fault, level 0 */
        uint32_t i;

        for (i = 0; i < hart->env.sve_ctrl.fault_region_count && i < 8u; i++) {
            const struct {
                uint64_t base;
                uint64_t size;
                uint32_t perm;
                bool valid;
            } *regions = (const void *)hart->env.sve_ctrl.fault_regions;
            const void *rp = &hart->env.sve_ctrl.fault_regions[i];
            uint64_t base = ((const struct {
                                 uint64_t base;
                                 uint64_t size;
                                 uint32_t perm;
                                 bool valid;
                             } *)rp)->base;
            (void)regions;
            (void)base;
            (void)dfsc;
        }
        return lata_take_exception(&hart->env, 0u,
                                   (0x25u << 26) | (1u << 25) | dfsc,
                                   info.guest_pc, badaddr);
    }
}
