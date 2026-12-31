/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Opt-in partitioned EDF: reservation table, validation and admission.
 *
 * Each hart holds at most CONFIG_SCHED_EDF_MAX reservations in a fixed table,
 * so admitting one never allocates. edf_slock guards every table and is a leaf:
 * admission reserves utilization under it and the caller changes the thread's
 * policy and priority after dropping it, so it is never held with a dispatch
 * lock. A thread's hart is fixed while it holds a reservation (set_runmask()
 * refuses an EDF thread), so a reservation is found by scanning that one hart's
 * table.
 *
 * Admission inflates each C to Q with the costs of edf-costs.h. Q depends on
 * the other reservations on the hart (P), so admitting, modifying or removing
 * one recomputes the Q of all of them (docs/edf-design.md, Admission).
 *
 * Jobs: each hart raises its own releases (edf_run), ranks its runnable jobs by
 * deadline into the dispatch band, and wakes the threads that ended their job
 * with sched_yield() (edf_yield).
 *
 * Accounting: the CPU-time billing of dispatch.c charges each stretch an EDF
 * thread runs to its current job (edf_charge), on the thread's own hart. The
 * release and the yield bill the running thread first, so a job is charged
 * exactly the time it ran.
 *
 * Enforcement: when a job starts a stretch, its hart's expiry is the start plus
 * the budget it has left (edf_stretch_begin). The timer trims to it and marks
 * the hart when it is due; edf_run then depletes the job: it counts a throttle
 * and takes the thread off the ready structure in STATE_WAITPAGE until the next
 * release. That state is entered outside any kernel call and no signal, cancel
 * or timeout ends it (force_ready leaves it), so the thread's registers are
 * never written with a kernel call's error; only EDF readies it, under
 * edf_slock's held flag. A kill or a stop takes effect at the release.
 */

#include <core/globals.h>
#include <edf.h>

#include "edf-costs.h"

void nsec2timespec(struct timespec *ts, uint64_t nsec); /* sched/policy.c */

/* Every intermediate of Q saturates here: a Q this large exceeds any period, so
 * it fails admission without overflowing.
 */
#define EDF_SAT (EDF_TIME_MAX + 1)

/* One tick at CONFIG_TIMER_HZ=1000, and one rdtime step, in ns. */
#define EDF_TICK_NS 1000000ULL
#define EDF_STEP_NS 100ULL

/* docs/edf-design.md, States. Running is a runnable job that is current on its
 * hart (thp->state == STATE_RUNNING); missed is an event, after which the job
 * is discarded and the reservation waits or takes its next release.
 */
enum edf_state {
    EDF_FREE = 0,   /* slot unused */
    EDF_REGISTERED, /* admitted, first release not reached */
    EDF_WAITING,    /* no pending job; blocked until the next release */
    EDF_RUNNABLE,   /* job pending with budget left, on the ready structure */
    EDF_DEPLETED,   /* job used its Q; throttled until the next release */
};

struct edf_res {
    thread_t *thp;
    uint64_t budget;    /* C as the caller passed it, ns */
    uint64_t period;    /* T = D, ns */
    uint64_t q;         /* Q for the next release, ns */
    uint32_t util;      /* ceil(Q / T * EDF_UTIL_ONE) */
    uint32_t index;     /* admission order, for ties */
    uint32_t throttles; /* jobs that depleted their budget */
    enum edf_state state;

    /* The current job. A modification changes q, period and budget at once but
     * the current job keeps q_job and deadline; the next release copies them
     * (docs/edf-design.md, Modification). Written by the owner hart, or under
     * edf_slock before the first release.
     */
    uint32_t job;          /* index of the current job, from 1; 0 before */
    uint64_t q_job;        /* Q of the current job, ns */
    uint64_t release;      /* release time of the current job, ns */
    uint64_t deadline;     /* release + T of the current job, ns */
    uint64_t next_release; /* release time of the next job, ns */
    uint64_t remaining;    /* budget the current job has left, ns */
    uint64_t used;         /* time charged to the current job, ns */
    uint32_t misses;       /* jobs that reached their deadline unfinished */

    /* The wait edf_yield() opened: the release ends it only while parked, and
     * only if the thread is still in that wait (wait_seq).
     */
    uint32_t wait_seq;
    bool parked;

    /* Depleted and held off the ready structure in STATE_WAITPAGE: the release,
     * or a removal, readies it.
     */
    bool held;
};

/* One hart's reservations as admission sees them: a slot is used when its
 * period is nonzero.
 */
struct edf_cand {
    uint64_t budget[CONFIG_SCHED_EDF_MAX];
    uint64_t period[CONFIG_SCHED_EDF_MAX];
    uint64_t q[CONFIG_SCHED_EDF_MAX];
    uint32_t util[CONFIG_SCHED_EDF_MAX];
};

struct edf_hart {
    struct edf_res res[CONFIG_SCHED_EDF_MAX];
    unsigned nres;
    uint32_t util; /* sum of res[].util */
};

static kspinlock_t edf_slock = {
    .spin.name = "edf_slock",
    .class_id = LOCK_CLASS_EDF,
    .owner_hart = 0xFF,
};
static struct edf_hart edf_harts[CONFIG_PROCESSORS_MAX];
static uint32_t edf_next_index;

/* Written under edf_slock, read lockless by the timer code (edf.h). */
uint64_t edf_release_next[CONFIG_PROCESSORS_MAX] = {
    [0 ... CONFIG_PROCESSORS_MAX - 1] = UINT64_MAX,
};
uint64_t edf_expiry[CONFIG_PROCESSORS_MAX] = {
    [0 ... CONFIG_PROCESSORS_MAX - 1] = UINT64_MAX,
};
/* The expiry the hart's timer was last programmed with (cpu-misc.c). */
uint64_t edf_armed[CONFIG_PROCESSORS_MAX] = {
    [0 ... CONFIG_PROCESSORS_MAX - 1] = UINT64_MAX,
};
uint8_t edf_due[CONFIG_PROCESSORS_MAX];

/* Held threads whose reservation was removed, to be readied by their own hart
 * (edf_run), since the removal may run on another hart while the depletion is
 * still taking the thread off this one. Under edf_slock.
 */
static thread_t *edf_orphan[CONFIG_PROCESSORS_MAX][2 * CONFIG_SCHED_EDF_MAX];
static unsigned edf_norphan[CONFIG_PROCESSORS_MAX];

/* The hart a runmask allows when it allows exactly one, or -1 when it allows
 * none or several. The runmask is kept inverted: a set bit forbids the hart.
 */
static int edf_single_hart(uint32_t inverted_runmask)
{
    uint32_t allowed = ~inverted_runmask;
    int hart = 0;

    if (allowed == 0 || (allowed & (allowed - 1)) != 0)
        return -1;
    /* No __builtin_ctz: the kernel links no libgcc and the ISA has no Zbb. */
    while (!(allowed & 1u)) {
        allowed >>= 1;
        hart++;
    }
    return hart;
}

static bool edf_timespec_ns(const struct timespec *ts, uint64_t *ns)
{
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L)
        return false;
    if ((uint64_t) ts->tv_sec > EDF_TIME_MAX / 1000000000ULL)
        return false;
    *ns = timespec2nsec(ts);
    return true;
}

static uint32_t edf_util(uint64_t q, uint64_t period)
{
    /* q <= period <= 2^40, so the shifted q fits in 64 bits. */
    return (uint32_t) (((q << EDF_UTIL_SHIFT) + period - 1) / period);
}

static uint64_t edf_add_sat(uint64_t a, uint64_t b)
{
    /* Both are at most EDF_SAT (2^40 + 1), so the sum cannot wrap. */
    return a + b > EDF_SAT ? EDF_SAT : a + b;
}

static uint64_t edf_mul_sat(uint64_t a, uint64_t b)
{
    if (a != 0 && b > EDF_SAT / a)
        return EDF_SAT;
    return a * b > EDF_SAT ? EDF_SAT : a * b;
}

static uint64_t edf_div_up(uint64_t a, uint64_t b)
{
    return a / b + (a % b != 0);
}

/* Bits set in a 64-bit mask, without a loop or libgcc. */
static unsigned edf_popcount64(uint64_t x)
{
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (unsigned) ((x * 0x0101010101010101ULL) >> 56);
}

/* The cost row for the running shift, or NULL. */
static const struct edf_costs *edf_costs_now(void)
{
    for (unsigned i = 0; i < sizeof(edf_cost_table) / sizeof(edf_cost_table[0]);
         i++)
        if (edf_cost_table[i].shift == kopt.icount_shift)
            return &edf_cost_table[i];
    return NULL;
}

/* r_1 / r_m in thousandths for m = the harts in LEGAL_CPU_BITMASK, or 0. */
static uint32_t edf_rate_now(void)
{
    unsigned m = edf_popcount64((uint64_t) LEGAL_CPU_BITMASK);

    for (unsigned i = 0; i < sizeof(edf_rate_table) / sizeof(edf_rate_table[0]);
         i++)
        if (edf_rate_table[i].harts == m)
            return edf_rate_table[i].milli;
    return 0;
}

/* Q of slot i of cand, given the other used slots on the hart
 * (docs/edf-design.md, Admission). Saturates at EDF_SAT.
 */
static uint64_t edf_q(const struct edf_cand *cand,
                      unsigned i,
                      const struct edf_costs *k,
                      uint32_t milli)
{
    uint64_t c = cand->budget[i], t = cand->period[i];
    uint64_t p = 0, instr, ns;

    for (unsigned j = 0; j < CONFIG_SCHED_EDF_MAX; j++)
        if (j != i && cand->period[j] != 0)
            p = edf_add_sat(p, edf_div_up(t, cand->period[j]));

    instr = edf_mul_sat(edf_div_up(c, EDF_TICK_NS), k->c_tick);
    instr = edf_add_sat(
        instr, edf_mul_sat(edf_add_sat(p, 1),
                           (uint64_t) k->c_cs + (uint64_t) k->c_settimer));
    instr = edf_add_sat(instr, 2 * (uint64_t) k->c_sys);

    /* instr <= 2^40 + 1 and s is a table shift (at most 10), so the shifted
     * count and its product with milli (well below 2^13) fit in 64 bits.
     */
    ns = edf_mul_sat(instr << k->shift, milli);
    /* A saturated product must stay saturated through the division. */
    if (ns >= EDF_SAT)
        return EDF_SAT;
    ns = edf_div_up(ns, 1000);
    ns = edf_add_sat(c, ns);

    /* Rounded up to a whole rdtime step. */
    ns = edf_div_up(ns, EDF_STEP_NS) * EDF_STEP_NS;
    return ns > EDF_SAT ? EDF_SAT : ns;
}

/* Compute Q and utilization for every used slot of cand.
 *
 * Returns true when the hart passes admission: the sum of the utilizations is
 * at most one.
 */
static bool edf_fit(struct edf_cand *cand,
                    const struct edf_costs *k,
                    uint32_t milli)
{
    uint64_t sum = 0;

    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++) {
        if (cand->period[i] == 0)
            continue;
        cand->q[i] = edf_q(cand, i, k, milli);
        if (cand->q[i] > cand->period[i])
            return false;
        cand->util[i] = edf_util(cand->q[i], cand->period[i]);
        sum += cand->util[i];
    }
    return sum <= EDF_UTIL_ONE;
}

/* The hart's reservations as a candidate set, all slots copied. */
static void edf_cand_from(struct edf_cand *cand, const struct edf_hart *h)
{
    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++) {
        bool used = h->res[i].state != EDF_FREE;

        cand->budget[i] = used ? h->res[i].budget : 0;
        cand->period[i] = used ? h->res[i].period : 0;
        cand->q[i] = 0;
        cand->util[i] = 0;
    }
}

/* Store the Q and utilization of an admitted candidate set. Each reservation
 * takes its new Q at its own next release (docs/edf-design.md, Modification).
 */
static void edf_commit(struct edf_hart *h, const struct edf_cand *cand)
{
    h->util = 0;
    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++) {
        if (h->res[i].state == EDF_FREE)
            continue;
        h->res[i].q = cand->q[i];
        h->res[i].util = cand->util[i];
        h->util += cand->util[i];
    }
}

static struct edf_res *edf_find_locked(thread_t *thp)
{
    int hart = edf_single_hart(thp->runmask);

    if (hart < 0 || hart >= CONFIG_PROCESSORS_MAX)
        return NULL;
    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++) {
        struct edf_res *r = &edf_harts[hart].res[i];

        if (r->state != EDF_FREE && r->thp == thp)
            return r;
    }
    return NULL;
}

/* Whether job a ranks before job b: the earlier absolute deadline, then the
 * lower task index, then the earlier release (docs/edf-design.md, States).
 */
static bool edf_before(const struct edf_res *a, const struct edf_res *b)
{
    if (a->deadline != b->deadline)
        return a->deadline < b->deadline;
    if (a->index != b->index)
        return a->index < b->index;
    return a->release < b->release;
}

/* A thread whose base priority has to change, collected under edf_slock and
 * applied after it is dropped (edf_apply), since a priority change takes the
 * dispatch lock and edf_slock is a leaf.
 */
struct edf_prio_change {
    thread_t *thp;
    uint8_t prio;
};

/* Rank hart h's runnable jobs (docs/edf-design.md, Precedence): rank r, 0 being
 * the earliest deadline, gets dispatch priority EDF_PRIO_TOP - r. Fills out
 * with the threads whose base priority differs from their rank's and returns
 * how many. Jobs that are not runnable keep their priority: they are blocked.
 * Caller holds edf_slock.
 */
static unsigned edf_rank_locked(const struct edf_hart *h,
                                struct edf_prio_change out[])
{
    unsigned order[CONFIG_SCHED_EDF_MAX];
    unsigned n = 0, changes = 0;

    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++)
        if (h->res[i].state == EDF_RUNNABLE)
            order[n++] = i;

    /* Insertion sort: at most CONFIG_SCHED_EDF_MAX (8) entries. */
    for (unsigned a = 1; a < n; a++) {
        unsigned x = order[a], b = a;

        while (b > 0 && edf_before(&h->res[x], &h->res[order[b - 1]])) {
            order[b] = order[b - 1];
            b--;
        }
        order[b] = x;
    }

    for (unsigned r = 0; r < n; r++) {
        thread_t *thp = h->res[order[r]].thp;
        uint8_t prio = (uint8_t) (EDF_PRIO_TOP - r);

        if (__atomic_load_n(&thp->real_priority, __ATOMIC_ACQUIRE) != prio) {
            out[changes].thp = thp;
            out[changes].prio = prio;
            changes++;
        }
    }
    return changes;
}

/* Apply the changes edf_rank_locked() collected. The caller holds no spinlock.
 * A thread that left the class since the lock was dropped is skipped: its new
 * policy set its priority.
 */
static void edf_apply(const struct edf_prio_change ch[], unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        if (__atomic_load_n(&ch[i].thp->policy, __ATOMIC_RELAXED) != SCHED_EDF)
            continue;
        thread_set_base_prio(ch[i].thp, ch[i].prio);
        thread_prio_update(ch[i].thp);
    }
}

/* Publish hart's earliest pending release for its timer (edf.h). Caller holds
 * edf_slock.
 */
static void edf_publish_locked(unsigned hart)
{
    const struct edf_hart *h = &edf_harts[hart];
    uint64_t next = UINT64_MAX;

    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++)
        if (h->res[i].state != EDF_FREE && h->res[i].next_release < next)
            next = h->res[i].next_release;
    __atomic_store_n(&edf_release_next[hart], next, __ATOMIC_RELEASE);
}

/* Raise r's release that is due at or before now (docs/edf-design.md, States).
 * Since D = T, the release is the current job's deadline: a job still runnable
 * there missed it and is discarded (a depleted one was throttled, not missed).
 * Whole periods that passed unseen (a release delayed past the next one) are
 * jobs released and missed at once. The new job takes the Q and T admitted last
 * (Modification). Caller holds edf_slock.
 */
static void edf_release_locked(struct edf_res *r, uint64_t now)
{
    uint64_t at = r->next_release;
    uint64_t skip = (now - at) / r->period;

    if (r->state == EDF_RUNNABLE)
        r->misses++;
    if (skip != 0) {
        r->job += (uint32_t) skip;
        r->misses += (uint32_t) skip;
        at += skip * r->period;
    }
    r->job++;
    r->q_job = r->q;
    r->release = at;
    r->deadline = at + r->period;
    r->next_release = r->deadline;
    r->remaining = r->q_job;
    r->used = 0;
    r->state = EDF_RUNNABLE;
}

/* Charge delta ns, a stretch of act's that just ended, to act's current job
 * (docs/edf-design.md, Enforcement: billing). Called by sched_account_switch()
 * on act's own hart with interrupts off, possibly under a dispatch lock, which
 * the leaf edf_slock may nest in. Only a runnable job is charged: a thread
 * running without a job (woken early from its wait, or not yet released) uses
 * no budget. The remaining budget stops at 0; acting on that is enforcement's.
 */
void edf_charge(thread_t *act, uint64_t delta)
{
    unsigned long flags;
    struct edf_res *r;

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(act);
    if (r && r->state == EDF_RUNNABLE) {
        r->used += delta;
        r->remaining = r->remaining > delta ? r->remaining - delta : 0;
    }
    kspinlock_unlock_irqrestore(&edf_slock, flags);
}

/* Start next's stretch on this hart at start (docs/edf-design.md, Enforcement:
 * budget expiry): the hart's expiry is start plus the budget next's job has
 * left, or none when next runs no EDF job. Called by sched_account_switch() and
 * sched_account_restart() on this hart with interrupts off, after the bill.
 */
void edf_stretch_begin(thread_t *next, uint64_t start)
{
    unsigned cpu = get_cpunum();
    uint64_t exp = UINT64_MAX;

    if (next && next->policy == SCHED_EDF) {
        unsigned long flags = kspinlock_lock_irqsave(&edf_slock);
        struct edf_res *r = edf_find_locked(next);

        if (r && r->state == EDF_RUNNABLE)
            exp = start + r->remaining;
        kspinlock_unlock_irqrestore(&edf_slock, flags);
    }
    if (__atomic_load_n(&edf_expiry[cpu], __ATOMIC_RELAXED) != exp)
        __atomic_store_n(&edf_expiry[cpu], exp, __ATOMIC_RELEASE);
}

/* A thread a release ends the wait of, collected under edf_slock: one parked in
 * edf_yield()'s sleep (claimed by its wait count), or one held after its
 * depletion (readied from STATE_WAITPAGE).
 */
struct edf_wake {
    thread_t *thp;
    uint32_t seq;
    bool held;
};

/* Ready thp, held in STATE_WAITPAGE by a depletion. Only EDF readies a thread
 * from that state, and only the one that cleared its held flag (or took it off
 * the orphan list) under edf_slock.
 */
static void edf_unhold(thread_t *thp)
{
    if (__atomic_load_n(&thp->state, __ATOMIC_ACQUIRE) == STATE_WAITPAGE)
        ready(thp);
}

/* Service hart cpu's due EDF events (docs/edf-design.md, States and
 * Enforcement), in the order of equal times: a release ends the previous job,
 * so a job still runnable there missed its deadline; then the job running on
 * the hart is depleted if it used its budget: its throttle is counted and it is
 * taken off the ready structure until its next release. The hart is re-ranked,
 * the current job's expiry restarted from now, and the threads the releases (or
 * removals) end the wait of are woken.
 *
 * Runs on cpu itself with no spinlock held, from the kernel exit path or the
 * idle loop, once the timer marked the hart (edf_check), an admission did, or a
 * removal left a held thread. Priorities are set before the wakes, so a woken
 * job enters the ready queue at its rank. A depleted current thread leaves the
 * hart last, by unready(), which switches to the next thread.
 */
void edf_run(unsigned cpu)
{
    struct edf_prio_change ch[CONFIG_SCHED_EDF_MAX];
    struct edf_wake wake[CONFIG_SCHED_EDF_MAX];
    thread_t *orphan[2 * CONFIG_SCHED_EDF_MAX];
    unsigned nch, nwake = 0, norphan;
    unsigned long flags, sie;
    thread_t *act, *deplete = NULL;
    uint64_t now, exp = UINT64_MAX;
#if defined(CONFIG_INSTRUMENTATION)
    uint32_t rel_res[CONFIG_SCHED_EDF_MAX], rel_job[CONFIG_SCHED_EDF_MAX];
    uint32_t dep_res = 0, dep_job = 0;
    unsigned nrel = 0;
#endif
    struct edf_hart *h;
    struct edf_res *r;

    if (cpu >= CONFIG_PROCESSORS_MAX)
        return;
    /* Cleared first, so an event that falls due meanwhile marks it again. */
    __atomic_store_n(&edf_due[cpu], 0, __ATOMIC_RELEASE);
    h = &edf_harts[cpu];
    act = get_active_thread(cpu);

    /* Bill the running thread first, so the time before the release goes to the
     * job that ran it, not to the one the release starts, and a depletion sees
     * the budget used up to now. Billing takes edf_slock itself, so it comes
     * before the lock.
     */
    sie = interrupt_save();
    sched_account_current();
    flags = kspinlock_lock_irqsave(&edf_slock);
    now = arch_timer_now_ns(qtimeptr);
    for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++) {
        r = &h->res[i];

        if (r->state == EDF_FREE || r->next_release > now)
            continue;
        edf_release_locked(r, now);
#if defined(CONFIG_INSTRUMENTATION)
        rel_res[nrel] = r->index;
        rel_job[nrel] = r->job;
        nrel++;
#endif
        if (r->parked || r->held) {
            wake[nwake].thp = r->thp;
            wake[nwake].seq = r->wait_seq;
            wake[nwake].held = r->held;
            nwake++;
            r->parked = false;
            r->held = false;
        }
    }

    r = (act && act->policy == SCHED_EDF) ? edf_find_locked(act) : NULL;
    if (r && r->state == EDF_RUNNABLE && r->remaining == 0) {
        r->state = EDF_DEPLETED;
        r->throttles++;
        r->held = true;
        deplete = act;
#if defined(CONFIG_INSTRUMENTATION)
        dep_res = r->index;
        dep_job = r->job;
#endif
    } else if (r && r->state == EDF_RUNNABLE) {
        exp = now + r->remaining;
    }
    __atomic_store_n(&edf_expiry[cpu], exp, __ATOMIC_RELEASE);

    norphan = edf_norphan[cpu];
    for (unsigned i = 0; i < norphan; i++)
        orphan[i] = edf_orphan[cpu][i];
    edf_norphan[cpu] = 0;

    nch = edf_rank_locked(h, ch);
    edf_publish_locked(cpu);
    kspinlock_unlock_irqrestore(&edf_slock, flags);
    interrupt_restore(sie);

    edf_apply(ch, nch);

#if defined(CONFIG_INSTRUMENTATION)
    /* One event per release (whole periods skipped at once give one, for the
     * job raised), then the depletion of the running job (Task G, step 8).
     */
    for (unsigned i = 0; i < nrel; i++)
        _TRACE_SYS_EMIT_EDF(RTMUX_TRACE_SYS_EDF_RELEASE, rel_res[i],
                            rel_job[i]);
    if (deplete)
        _TRACE_SYS_EMIT_EDF(RTMUX_TRACE_SYS_EDF_DEPLETE, dep_res, dep_job);
#endif

    /* A failed claim means the thread already left the wait (a signal, a
     * cancel, its exit): it runs on without this wake.
     */
    for (unsigned i = 0; i < nwake; i++) {
        if (wake[i].held)
            edf_unhold(wake[i].thp);
        else if (thread_wake_claim_blocked(wake[i].thp, wake[i].seq,
                                           STATE_NANOSLEEP, THREAD_WAIT_SLEEP))
            ready(wake[i].thp);
    }
    for (unsigned i = 0; i < norphan; i++)
        edf_unhold(orphan[i]);

    if (deplete) {
        /* The throttle: the job's thread leaves the ready structure. */
#if defined(CONFIG_INSTRUMENTATION)
        _TRACE_SYS_EMIT_EDF(RTMUX_TRACE_SYS_EDF_THROTTLE, dep_res, dep_job);
#endif
        unready(deplete, STATE_WAITPAGE);
    }
}

/* Validate a SCHED_EDF request, in the order of docs/edf-design.md
 * "Validation". The per-hart limit (ENOSPC) and admission (EBUSY) are
 * edf_admit()'s.
 */
int edf_param_ok(thread_t *thp, const struct sched_param *param)
{
    uint64_t budget, period;
    int hart;

    if (!(thp->process->priv_caps & RTMUX_PRIV_CAP_SCHED))
        return EPERM;
    if (!edf_timespec_ns(&param->ss_init_budget, &budget) ||
        !edf_timespec_ns(&param->ss_repl_period, &period))
        return EINVAL;
    if (budget == 0 || budget > period || period > EDF_TIME_MAX)
        return EINVAL;
    if (param->ss_low_priority != 0 || param->ss_max_repl != 0)
        return EINVAL;

    /* More than one hart is checked before hart validity, so that at CPUS=1 a
     * runmask naming harts 0 and 1 is refused by this rule, not by the next.
     */
    hart = edf_single_hart(thp->runmask);
    if (hart < 0)
        return EINVAL;
    if (hart >= CONFIG_PROCESSORS_MAX ||
        !((uint32_t) LEGAL_CPU_BITMASK & (1u << hart)))
        return EINVAL;
    if (arch_timer_now_ns(qtimeptr) > UINT64_MAX - period)
        return EINVAL;

    /* The costs that inflate C are counts at the icount shift; without it they
     * cannot be converted to time (docs/edf-design.md, Admission).
     */
    if (kopt.icount_shift < 0)
        return EINVAL;
    /* A shift or hart count with no row in the cost table is refused too. */
    if (!edf_costs_now() || edf_rate_now() == 0)
        return EINVAL;
    return EOK;
}

/* Admit thp on its hart, or change its C and T if it is already admitted (the
 * new values are tested against the hart without the old ones). The Q of every
 * reservation on the hart is recomputed for the new set; on EBUSY nothing
 * changes. Called after edf_param_ok().
 */
int edf_admit(thread_t *thp, const struct sched_param *param)
{
    uint64_t budget = timespec2nsec(&param->ss_init_budget);
    uint64_t period = timespec2nsec(&param->ss_repl_period);
    int hart = edf_single_hart(thp->runmask);
    const struct edf_costs *k = edf_costs_now();
    uint32_t milli = edf_rate_now();
    struct edf_cand cand;
    struct edf_hart *h;
    struct edf_res *r;
    unsigned slot = 0;
    unsigned long flags;
    bool is_new = false;

    if (hart < 0 || hart >= CONFIG_PROCESSORS_MAX || !k || milli == 0)
        return EINVAL;
    h = &edf_harts[hart];

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(thp);

    /* The table limit is its own error, so that a caller can tell it from an
     * admission failure.
     */
    if (!r && h->nres >= CONFIG_SCHED_EDF_MAX) {
        kspinlock_unlock_irqrestore(&edf_slock, flags);
        return ENOSPC;
    }
    if (r) {
        slot = (unsigned) (r - h->res);
    } else {
        while (h->res[slot].state != EDF_FREE)
            slot++;
    }

    edf_cand_from(&cand, h);
    cand.budget[slot] = budget;
    cand.period[slot] = period;
    if (!edf_fit(&cand, k, milli)) {
        kspinlock_unlock_irqrestore(&edf_slock, flags);
        return EBUSY;
    }

    if (!r) {
        r = &h->res[slot];
        r->thp = thp;
        r->index = edf_next_index++;
        r->throttles = 0;
        r->state = EDF_REGISTERED;
        r->job = 0;

        /* A reservation set with policy 8 alone takes its first release at
         * once; the set call gives a whole set one release base instead.
         */
        r->next_release = arch_timer_now_ns(qtimeptr);
        h->nres++;
        is_new = true;
    }
    r->budget = budget;
    r->period = period;
    edf_commit(h, &cand);
    edf_publish_locked((unsigned) hart);
    kspinlock_unlock_irqrestore(&edf_slock, flags);

    /* The first release is due now: mark the hart, and kick it when it is not
     * this one. Here the kernel call's exit raises it.
     */
    if (is_new) {
        __atomic_store_n(&edf_due[hart], 1, __ATOMIC_RELEASE);
        if ((unsigned) hart != get_cpunum())
            SENDIPI((unsigned) hart, IPI_RESCHED);
    }
    return EOK;
}

/* Candidate sets of the harts a set admission touches (edf_admit_set). Used
 * only under edf_slock, so one copy serves every caller.
 */
static struct edf_cand edf_set_cand[SCHED_EDF_SET_MAX];

/* Admit a set (the sched_edf_admit kcall, docs/edf-design.md ABI form 2): every
 * entry or none. Each thread must hold no reservation yet and be pinned to the
 * hart its entry names; SCHED_EDF_ANY is refused until Task K places it. On
 * success every entry is registered with the first release at one base, now,
 * plus its offset, and task indices in entry order (the model's tie rule); the
 * caller then moves each thread into the class with sched_thread(), which finds
 * the reservation and keeps its release.
 *
 * Returns EOK, EINVAL (a bad entry), ENOSPC (a hart's table is full) or EBUSY
 * (admission fails on a hart).
 */
int edf_admit_set(thread_t *const thp[],
                  const struct sched_param param[],
                  const uint64_t offset[],
                  const int hart[],
                  unsigned n)
{
    const struct edf_costs *k = edf_costs_now();
    uint32_t milli = edf_rate_now();
    unsigned slot[SCHED_EDF_SET_MAX], cand_of[SCHED_EDF_SET_MAX];
    int cand_hart[SCHED_EDF_SET_MAX];
    unsigned ncand = 0;
    unsigned long flags;
    uint64_t base;

    if (n == 0 || n > SCHED_EDF_SET_MAX || !k || milli == 0)
        return EINVAL;
    for (unsigned i = 0; i < n; i++) {
        int err = edf_param_ok(thp[i], &param[i]);

        if (err != EOK)
            return err;
        /* The entry's hart is the one the thread is pinned to. */
        if (hart[i] == SCHED_EDF_ANY ||
            hart[i] != edf_single_hart(thp[i]->runmask))
            return EINVAL;
        if (offset[i] > EDF_TIME_MAX)
            return EINVAL;
        for (unsigned j = 0; j < i; j++)
            if (thp[j] == thp[i])
                return EINVAL;
    }

    flags = kspinlock_lock_irqsave(&edf_slock);
    base = arch_timer_now_ns(qtimeptr);

    /* One candidate per hart touched: the hart's table plus its new entries,
     * each in a free slot.
     */
    for (unsigned i = 0; i < n; i++) {
        struct edf_cand *c;
        struct edf_hart *h = &edf_harts[hart[i]];
        unsigned ci = 0, s = 0;

        if (edf_find_locked(thp[i]) || base > UINT64_MAX - EDF_TIME_MAX * 2) {
            kspinlock_unlock_irqrestore(&edf_slock, flags);
            return EINVAL;
        }
        while (ci < ncand && cand_hart[ci] != hart[i])
            ci++;
        if (ci == ncand) {
            edf_cand_from(&edf_set_cand[ci], h);
            cand_hart[ci] = hart[i];
            ncand++;
        }
        c = &edf_set_cand[ci];
        while (s < CONFIG_SCHED_EDF_MAX && c->period[s] != 0)
            s++;
        if (s == CONFIG_SCHED_EDF_MAX) {
            kspinlock_unlock_irqrestore(&edf_slock, flags);
            return ENOSPC;
        }
        c->budget[s] = timespec2nsec(&param[i].ss_init_budget);
        c->period[s] = timespec2nsec(&param[i].ss_repl_period);
        slot[i] = s;
        cand_of[i] = ci;
    }
    for (unsigned ci = 0; ci < ncand; ci++)
        if (!edf_fit(&edf_set_cand[ci], k, milli)) {
            kspinlock_unlock_irqrestore(&edf_slock, flags);
            return EBUSY;
        }

    for (unsigned i = 0; i < n; i++) {
        struct edf_hart *h = &edf_harts[hart[i]];
        struct edf_res *r = &h->res[slot[i]];

        memset(r, 0, sizeof(*r));
        r->thp = thp[i];
        r->index = edf_next_index++;
        r->state = EDF_REGISTERED;
        r->budget = edf_set_cand[cand_of[i]].budget[slot[i]];
        r->period = edf_set_cand[cand_of[i]].period[slot[i]];
        r->next_release = base + offset[i];
        h->nres++;
    }
    for (unsigned ci = 0; ci < ncand; ci++) {
        edf_commit(&edf_harts[cand_hart[ci]], &edf_set_cand[ci]);
        edf_publish_locked((unsigned) cand_hart[ci]);
    }
    kspinlock_unlock_irqrestore(&edf_slock, flags);
    return EOK;
}

/* Mark the harts of a set admitted by edf_admit_set() due, so each raises the
 * releases already reached (offset 0) at its next kernel exit; a later release
 * is in edf_release_next and the timer finds it.
 */
void edf_kick_set(const int hart[], unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        unsigned h = (unsigned) hart[i];

        __atomic_store_n(&edf_due[h], 1, __ATOMIC_RELEASE);
        if (h != get_cpunum())
            SENDIPI(h, IPI_RESCHED);
    }
}

/* Drop thp's reservation, if it has one. Its utilization returns to the hart
 * and the Q of the others is recomputed without it.
 */
void edf_remove(thread_t *thp)
{
    const struct edf_costs *k = edf_costs_now();
    uint32_t milli = edf_rate_now();
    struct edf_cand cand;
    unsigned long flags;
    struct edf_res *r;
    int kick = -1;

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(thp);
    if (r) {
        unsigned hart = (unsigned) edf_single_hart(thp->runmask);
        struct edf_hart *h = &edf_harts[hart];

        /* A held thread would stay off the ready structure with nothing left to
         * ready it: its own hart readies it (edf_run), which also keeps the
         * wake after the depletion that may still be taking it off there. A
         * hart holds at most CONFIG_SCHED_EDF_MAX threads and drains the list
         * at its next kernel exit, so twice that is never reached.
         */
        if (r->held) {
            CRASHCHECK(edf_norphan[hart] >= 2 * CONFIG_SCHED_EDF_MAX);
            edf_orphan[hart][edf_norphan[hart]++] = thp;
            kick = (int) hart;
        }
        h->util -= r->util;
        h->nres--;
        memset(r, 0, sizeof(*r));

        /* Fewer reservations only lower P, so the smaller set always fits.
         * Without a cost row (a hart dropped since admission) the others keep
         * their Q.
         */
        if (k && milli != 0) {
            edf_cand_from(&cand, h);
            (void) edf_fit(&cand, k, milli);
            edf_commit(h, &cand);
        }
        edf_publish_locked(hart); /* its pending release goes with it */
    }
    kspinlock_unlock_irqrestore(&edf_slock, flags);

    /* A pending expiry of the removed job finds no job and depletes nothing,
     * and the hart's next edf_run() restarts the expiry from its current job.
     */
    if (kick >= 0) {
        __atomic_store_n(&edf_due[kick], 1, __ATOMIC_RELEASE);
        if ((unsigned) kick != get_cpunum())
            SENDIPI((unsigned) kick, IPI_RESCHED);
    }
}

/* sched_yield() by an EDF thread ends its current job (docs/edf-design.md,
 * States: running -> waiting) and blocks the thread until its next release.
 * Returns false when act holds no reservation, so the yield is an ordinary one.
 *
 * No re-ranking is needed: the job leaves the runnable set, which keeps the
 * order of the others, and every one of them still outranks every non-EDF
 * thread. The release re-ranks the hart.
 *
 * The thread waits in STATE_NANOSLEEP through the lockless sleep wait that
 * ksys_timer_timeout uses (kernel/time/timer.c), so a signal, a cancel or the
 * thread's exit ends the wait by the paths that already handle that state. The
 * release ends it by claiming the wait on the owner hart.
 */
bool edf_yield(thread_t *act)
{
    unsigned long flags, sie;
    struct edf_res *r;

    if (PENDCAN(tls_flags_load(act))) {
        SETKIP_FUNC(act, act->process->canstub);
        return true;
    }

    /* Bill the job up to its end before it stops being runnable, so its last
     * stretch is charged to it (edf_charge charges only a runnable job).
     */
    sie = interrupt_save();
    sched_account_current();
    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(act);
    if (!r) {
        kspinlock_unlock_irqrestore(&edf_slock, flags);
        interrupt_restore(sie);
        return false;
    }

    /* A job ends here. A thread woken early from its wait (a signal) that
     * yields again only goes back to waiting for the same release.
     */
    if (r->state == EDF_RUNNABLE)
        r->state = EDF_WAITING;

    /* Open the wait under the lock, so the release sees which one to end. */
    thread_wake_open(act, THREAD_WAIT_SLEEP);
    r->wait_seq = thread_wake_seq(act);
    r->parked = true;
    kspinlock_unlock_irqrestore(&edf_slock, flags);
    interrupt_restore(sie);

    act->args.to.timeptr = NULL; /* no time left to write back */
    SETKSTATUS(act, EOK);
    inject_block_stall(act);
    act->state = STATE_NANOSLEEP;
    _TRACE_TH_EMIT_STATE(act, NANOSLEEP);
    block();
    return true;
}

/* Fill the get side of the ABI (docs/edf-design.md): C and T as set, the hart
 * in ss_low_priority and the throttle count in ss_max_repl.
 */
void edf_get_param(thread_t *thp, struct sched_param *param)
{
    unsigned long flags;
    struct edf_res *r;

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(thp);
    if (r) {
        nsec2timespec(&param->ss_init_budget, r->budget);
        nsec2timespec(&param->ss_repl_period, r->period);
        param->ss_low_priority = edf_single_hart(thp->runmask);
        param->ss_max_repl = (int) r->throttles;
    }
    kspinlock_unlock_irqrestore(&edf_slock, flags);
}
