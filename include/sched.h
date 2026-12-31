/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* sched.h */
#ifndef _SCHED_H_INCLUDED
#define _SCHED_H_INCLUDED

#ifndef __TYPES_H_INCLUDED
#include <sys/types.h>
#endif

#ifndef _TIME_H_INCLUDED
#include <time.h>
#endif

#ifndef __PLATFORM_H_INCLUDED
#include <sys/platform.h>
#endif

__BEGIN_DECLS

#define SCHED_FIFO 1
#define SCHED_RR 2
#define SCHED_OTHER 3
#define SCHED_SPORADIC 4
#define SCHED_EDF 8 /* kernels built with CONFIG_SCHED_EDF only */

/* SCHED_EDF parameters in struct sched_param (docs/edf-design.md, ABI). On set,
 * the budget C and period T; the other two must be 0. On get, C and T as set,
 * the reservation's hart and its throttle count.
 */
#define SCHED_EDF_BUDGET(p) ((p)->ss_init_budget)
#define SCHED_EDF_PERIOD(p) ((p)->ss_repl_period)
#define SCHED_EDF_HART(p) ((p)->ss_low_priority)
#define SCHED_EDF_THROTTLES(p) ((p)->ss_max_repl)

/* One entry of a set for __sched_edf_admit() (docs/edf-design.md, ABI, form 2).
 * The call admits every entry or none and gives the whole set one release base:
 * entry i is first released at base + offset. A thread is named by its tid in
 * the calling process and must already be pinned to hart.
 */
#define SCHED_EDF_ANY \
    (-1) /* placed by the kernel (Task K); EINVAL until then */
#define SCHED_EDF_SET_MAX 8

struct sched_edf_entry {
    int tid;                /* thread of the calling process, from 1 */
    int hart;               /* hart index, or SCHED_EDF_ANY */
    struct timespec budget; /* C */
    struct timespec period; /* T = D */
    struct timespec offset; /* first release after the set's base */
};

/* 1003.1b */
extern int sched_getparam(pid_t __pid, struct sched_param *__parms);
extern int sched_getscheduler(pid_t __pid);
extern int sched_setparam(pid_t __pid, const struct sched_param *__parms);
extern int sched_setscheduler(pid_t __pid,
                              int __policy,
                              const struct sched_param *__parms);
extern int sched_yield(void);
extern int sched_rr_get_interval(pid_t __pid, struct timespec *__t);
extern int sched_get_priority_min(int __alg);
extern int sched_get_priority_max(int __alg);

__END_DECLS

#endif
