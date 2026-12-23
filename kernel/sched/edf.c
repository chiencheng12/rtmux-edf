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
 * Releases, budget accounting, enforcement and deadline ranking are not here
 * yet; an admitted thread runs at EDF_PRIO_TOP.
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

enum edf_state {
    EDF_FREE = 0,   /* slot unused */
    EDF_REGISTERED, /* admitted, first release not reached */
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
        h->nres++;
    }
    r->budget = budget;
    r->period = period;
    edf_commit(h, &cand);
    kspinlock_unlock_irqrestore(&edf_slock, flags);
    return EOK;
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

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(thp);
    if (r) {
        struct edf_hart *h = &edf_harts[edf_single_hart(thp->runmask)];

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
    }
    kspinlock_unlock_irqrestore(&edf_slock, flags);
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
