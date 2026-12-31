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
int edf_admit_set(thread_t *const thp[],
                  const struct sched_param param[],
                  const uint64_t offset[],
                  const int hart[],
                  unsigned n);
void edf_kick_set(const int hart[], unsigned n);
void edf_get_param(thread_t *thp, struct sched_param *param);
bool edf_yield(thread_t *act);

/* Billing (dispatch.c): charge a stretch act ran to its current job, and start
 * the stretch of next on this hart at start.
 */
void edf_charge(thread_t *act, uint64_t delta);
void edf_stretch_begin(thread_t *next, uint64_t start);

/* Per-hart EDF events (docs/edf-design.md, Enforcement), in arch_timer_now_ns()
 * ns, all ones when there is none: the earliest pending release, and the time
 * the job running on the hart uses up its budget (its expiry). Both are read
 * lockless by the hart's timer code, which trims its interrupt to the earlier
 * one and, once one is due, marks the hart (edf_due). The hart then runs
 * edf_run() on its way out of the kernel or in its idle loop: it raises the
 * releases and depletes a job that used its budget. The mark is also the
 * pending-expiry flag of a timer interrupt taken inside a kernel call, which
 * returns early: the call's exit services it.
 */
extern uint64_t edf_release_next[CONFIG_PROCESSORS_MAX];
extern uint64_t edf_expiry[CONFIG_PROCESSORS_MAX];
extern uint64_t edf_armed[CONFIG_PROCESSORS_MAX];
extern uint8_t edf_due[CONFIG_PROCESSORS_MAX];

static inline uint64_t edf_next_release(unsigned cpu)
{
    return __atomic_load_n(&edf_release_next[cpu], __ATOMIC_ACQUIRE);
}

static inline uint64_t edf_next_event(unsigned cpu)
{
    uint64_t rel = edf_next_release(cpu);
    uint64_t exp = __atomic_load_n(&edf_expiry[cpu], __ATOMIC_ACQUIRE);

    return rel < exp ? rel : exp;
}

static inline bool edf_pending(unsigned cpu)
{
    return __atomic_load_n(&edf_due[cpu], __ATOMIC_ACQUIRE) != 0;
}

/* Called by hart cpu's timer code with the time it read. */
static inline void edf_check(unsigned cpu, uint64_t now)
{
    if (edf_next_event(cpu) <= now)
        __atomic_store_n(&edf_due[cpu], 1, __ATOMIC_RELEASE);
}

/* A job started running since the timer was last programmed, so its expiry is
 * not armed yet (arch_timer_edf_rearm).
 */
static inline bool edf_rearm_due(unsigned cpu)
{
    uint64_t exp = __atomic_load_n(&edf_expiry[cpu], __ATOMIC_ACQUIRE);

    return exp != UINT64_MAX &&
           exp != __atomic_load_n(&edf_armed[cpu], __ATOMIC_RELAXED);
}

void edf_run(unsigned cpu);
void arch_timer_edf_rearm(void); /* arch/riscv/cpu-misc.c */

#else /* !CONFIG_SCHED_EDF */

static inline bool edf_pending(unsigned cpu)
{
    (void) cpu;
    return false;
}

static inline bool edf_rearm_due(unsigned cpu)
{
    (void) cpu;
    return false;
}

static inline void edf_run(unsigned cpu)
{
    (void) cpu;
}

static inline void arch_timer_edf_rearm(void) {}

#endif /* CONFIG_SCHED_EDF */

#endif /* _KERNEL_EDF_H */
