/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * kernel/edf.h — opt-in partitioned EDF class (CONFIG_SCHED_EDF).
 *
 * A reservation is one thread with budget Q and period T = D, pinned to one
 * hart. See docs/edf-design.md.
 */

#ifndef _KERNEL_EDF_H
#define _KERNEL_EDF_H

#ifdef CONFIG_SCHED_EDF

#include <sys/priority-bands.h>

/* The dispatch band: just above the default user maximum, one level per
 * reservation a hart can hold. The runnable job with the earliest deadline runs
 * at EDF_PRIO_TOP.
 */
#define EDF_PRIO_BASE (RTMUX_PRIO_USER_MAX_DEFAULT + 1)
#define EDF_PRIO_TOP (RTMUX_PRIO_USER_MAX_DEFAULT + CONFIG_SCHED_EDF_MAX)

/* Largest budget or period, in ns (about 18 minutes). */
#define EDF_TIME_MAX (1ULL << 40)

/* Utilization is kept in fixed point with this many fraction bits, rounded up
 * per reservation, so the admission test errs toward rejecting.
 */
#define EDF_UTIL_SHIFT 20
#define EDF_UTIL_ONE (1U << EDF_UTIL_SHIFT)

int edf_param_ok(thread_t *thp, const struct sched_param *param);
int edf_admit(thread_t *thp, const struct sched_param *param);
void edf_remove(thread_t *thp);
void edf_get_param(thread_t *thp, struct sched_param *param);
bool edf_yield(thread_t *act);

/* Billing (dispatch.c): charge a stretch act ran to its current job. */
void edf_charge(thread_t *act, uint64_t delta);

/* Releases (docs/edf-design.md, Enforcement). Each hart's earliest pending
 * release, in arch_timer_now_ns() ns (all ones when it has none), is read
 * lockless by its timer code; the timer marks the hart once it is due, and the
 * hart raises the releases in edf_release_run() on its way out of the kernel or
 * in its idle loop.
 */
extern uint64_t edf_release_next[CONFIG_PROCESSORS_MAX];
extern uint8_t edf_release_due[CONFIG_PROCESSORS_MAX];

static inline uint64_t edf_next_release(unsigned cpu)
{
    return __atomic_load_n(&edf_release_next[cpu], __ATOMIC_ACQUIRE);
}

static inline bool edf_release_pending(unsigned cpu)
{
    return __atomic_load_n(&edf_release_due[cpu], __ATOMIC_ACQUIRE) != 0;
}

/* Called from the timer interrupt of hart cpu with the time it read. */
static inline void edf_release_check(unsigned cpu, uint64_t now)
{
    if (edf_next_release(cpu) <= now)
        __atomic_store_n(&edf_release_due[cpu], 1, __ATOMIC_RELEASE);
}

void edf_release_run(unsigned cpu);

#else /* !CONFIG_SCHED_EDF */

static inline bool edf_release_pending(unsigned cpu)
{
    (void) cpu;
    return false;
}

static inline void edf_release_run(unsigned cpu)
{
    (void) cpu;
}

#endif /* CONFIG_SCHED_EDF */

#endif /* _KERNEL_EDF_H */
