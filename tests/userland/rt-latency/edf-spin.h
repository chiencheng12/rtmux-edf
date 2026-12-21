/*
 * edf-spin.h - spin loops of known instruction count for the EDF prototype.
 *
 * Under QEMU -icount every guest instruction advances virtual time by 2^shift
 * ns, so a loop whose instruction count is fixed by construction is a clock.
 * The loops are written in assembly so the count does not depend on the
 * compiler. docs/evidence/edf-qemu.md records the objdump of each loop.
 *
 *   edf_spin_iters(n)          n iterations of EDF_SPIN_INSNS_PER_ITER
 *                              instructions (plus a fixed entry cost).
 *   edf_spin_until(end, &n)    spin until rdtime >= end; each outer pass is
 *                              EDF_SPIN_OUTER_INSNS instructions and n counts
 *                              the passes, so W = n * EDF_SPIN_OUTER_INSNS.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RT_LATENCY_EDF_SPIN_H
#define RT_LATENCY_EDF_SPIN_H

#include <stdint.h>

/* Inner loop: addi + bnez. */
#define EDF_SPIN_INSNS_PER_ITER 2
/* Inner passes per outer pass of edf_spin_until(). */
#define EDF_SPIN_INNER 1000
/* One outer pass: li, EDF_SPIN_INNER inner iterations, addi, rdtime, bltu. */
#define EDF_SPIN_OUTER_INSNS (EDF_SPIN_INNER * EDF_SPIN_INSNS_PER_ITER + 4)

static inline uint64_t edf_rdtime(void)
{
    uint64_t t;

    __asm__ volatile("rdtime %0" : "=r"(t));
    return t;
}

/* n > 0 iterations of exactly EDF_SPIN_INSNS_PER_ITER instructions. */
static inline void edf_spin_iters(uint64_t n)
{
    __asm__ volatile(
        "1: addi %0, %0, -1\n"
        "   bnez %0, 1b\n"
        : "+r"(n)
        :
        : "memory");
}

/* Spin until rdtime >= end. Returns the number of outer passes in *passes;
 * at least one pass always runs.
 */
static inline void edf_spin_until(uint64_t end, uint64_t *passes)
{
    uint64_t n = 0, inner, now;

    __asm__ volatile(
        "1: li %1, %4\n"
        "2: addi %1, %1, -1\n"
        "   bnez %1, 2b\n"
        "   addi %0, %0, 1\n"
        "   rdtime %2\n"
        "   bltu %2, %3, 1b\n"
        : "+r"(n), "=&r"(inner), "=&r"(now)
        : "r"(end), "i"(EDF_SPIN_INNER)
        : "memory");
    *passes = n;
}

#endif /* RT_LATENCY_EDF_SPIN_H */
