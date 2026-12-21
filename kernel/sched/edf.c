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
 * Releases, budget accounting, enforcement and deadline ranking are not here
 * yet; an admitted thread runs at EDF_PRIO_TOP.
 */

#include <core/globals.h>
#include <edf.h>

void nsec2timespec(struct timespec *ts, uint64_t nsec); /* sched/policy.c */

enum edf_state {
    EDF_FREE = 0,   /* slot unused */
    EDF_REGISTERED, /* admitted, first release not reached */
};

struct edf_res {
    thread_t *thp;
    uint64_t budget;    /* C as the caller passed it, ns */
    uint64_t period;    /* T = D, ns */
    uint32_t util;      /* ceil(C / T * EDF_UTIL_ONE) */
    uint32_t index;     /* admission order, for ties */
    uint32_t throttles; /* jobs that depleted their budget */
    enum edf_state state;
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

static uint32_t edf_util(uint64_t budget, uint64_t period)
{
    /* budget <= period <= 2^40, so the shifted budget fits in 64 bits. */
    return (uint32_t) (((budget << EDF_UTIL_SHIFT) + period - 1) / period);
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
    return EOK;
}

/* Admit thp on its hart, or change its C and T if it is already admitted (the
 * new values are tested against the hart without the old ones). Called after
 * edf_param_ok().
 */
int edf_admit(thread_t *thp, const struct sched_param *param)
{
    uint64_t budget = timespec2nsec(&param->ss_init_budget);
    uint64_t period = timespec2nsec(&param->ss_repl_period);
    uint32_t util = edf_util(budget, period);
    int hart = edf_single_hart(thp->runmask);
    struct edf_hart *h;
    struct edf_res *r;
    uint32_t others;
    unsigned long flags;

    if (hart < 0 || hart >= CONFIG_PROCESSORS_MAX)
        return EINVAL;
    h = &edf_harts[hart];

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(thp);
    others = h->util - (r ? r->util : 0);

    /* The table limit is its own error, so that a caller can tell it from an
     * admission failure.
     */
    if (!r && h->nres >= CONFIG_SCHED_EDF_MAX) {
        kspinlock_unlock_irqrestore(&edf_slock, flags);
        return ENOSPC;
    }
    if (util > EDF_UTIL_ONE - others) {
        kspinlock_unlock_irqrestore(&edf_slock, flags);
        return EBUSY;
    }
    if (!r) {
        for (unsigned i = 0; i < CONFIG_SCHED_EDF_MAX; i++) {
            if (h->res[i].state == EDF_FREE) {
                r = &h->res[i];
                break;
            }
        }
        r->thp = thp;
        r->index = edf_next_index++;
        r->throttles = 0;
        r->state = EDF_REGISTERED;
        h->nres++;
    }
    r->budget = budget;
    r->period = period;
    r->util = util;
    h->util = others + util;
    kspinlock_unlock_irqrestore(&edf_slock, flags);
    return EOK;
}

/* Drop thp's reservation, if it has one, and return its utilization. */
void edf_remove(thread_t *thp)
{
    unsigned long flags;
    struct edf_res *r;

    flags = kspinlock_lock_irqsave(&edf_slock);
    r = edf_find_locked(thp);
    if (r) {
        struct edf_hart *h = &edf_harts[edf_single_hart(thp->runmask)];

        h->util -= r->util;
        h->nres--;
        memset(r, 0, sizeof(*r));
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
