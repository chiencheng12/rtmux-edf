/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * kernel/sched/edf-costs.h — the costs that inflate an EDF budget C to Q.
 *
 * docs/edf-design.md (Admission): Q = C + (ceil(C / 1 ms) * c_tick + (1 + P) *
 * (c_cs + c_settimer) + 2 * c_sys) * 2^s * r_1 / r_m. The costs are instruction
 * counts at the icount shift s, each the per-event maximum from calibration.tsv
 * (Task E); r_1 / r_m is the slowdown of one hart when m harts share QEMU's
 * single TCG thread, from calibration-harts.tsv.
 *
 * PROVISIONAL. Until the Task E calibration runs land, the only row is shift 1,
 * from a single trial on 2026-12-21, and the hart ratios are rounded. These
 * values are for development only: no result in the report may use them. A
 * shift or hart count with no row makes SCHED_EDF fail with EINVAL.
 *
 * Included by kernel/sched/edf.c only.
 */

#ifndef _KERNEL_SCHED_EDF_COSTS_H
#define _KERNEL_SCHED_EDF_COSTS_H

#define EDF_COSTS_PROVISIONAL 1

/* Instruction counts at one icount shift. */
struct edf_costs {
    int shift;
    uint32_t c_tick;     /* one tick interrupt (largest per-run count) */
    uint32_t c_cs;       /* one context switch */
    uint32_t c_settimer; /* one timer_settime re-arm */
    uint32_t c_sys;      /* one system call */
};

/* r_1 / r_m at m harts, in thousandths, rounded up. */
struct edf_rate {
    unsigned harts;
    uint32_t milli;
};

static const struct edf_costs edf_cost_table[] = {
    {.shift = 1,
     .c_tick = 1624,
     .c_cs = 825,
     .c_settimer = 1550,
     .c_sys = 1100},
};

static const struct edf_rate edf_rate_table[] = {
    {.harts = 1, .milli = 1000},
    {.harts = 2, .milli = 2000},
    {.harts = 4, .milli = 4000},
};

#endif /* _KERNEL_SCHED_EDF_COSTS_H */
