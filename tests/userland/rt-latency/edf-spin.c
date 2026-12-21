/*
 * edf-spin - instruction-cost probes for the opt-in EDF prototype (Task E).
 *
 * Each probe prints raw rdtime counts; the host converts them to instructions
 * (a time in ns is ns / 2^shift instructions under -icount). Every timed loop
 * runs WARMUP untimed passes first and then N_SAMPLES (1,000, fixed) timed
 * ones. A summary line gives the lower median (element (n - 1) / 2 of the
 * sorted samples), the minimum and the maximum, in rdtime steps.
 *
 *   --spin      spin W instructions through 1 s of virtual time (c_tick)
 *   --bracket   1,000 empty rdtime brackets (the bracket's own cost)
 *   --nop       1,000 bracketed NOP kernel calls, slot 0 (c_sys)
 *   --settimer  1,000 bracketed timer re-arms, __timer_settime (c_settimer)
 *   --yield     yield ping-pong, two SCHED_FIFO threads of equal priority on
 *               hart 0, 1,000 rounds of 2 kernel calls and 2 switches (c_cs)
 *   --wake      1,000 cross-hart wakes, hart 0 posts a semaphore that a
 *               thread on hart 1 waits on (c_ipi); needs 2 harts
 *   --timer     1,000 one-shot 1 ms timers, each waited for as a notification
 *   --sleep     1,000 nanosleep(1 ms) calls
 *   --harts     every hart spins for 1 s of virtual time and prints its pass
 *               count and the gaps between its rdtime reads (edf-calib-harts)
 *   --calib     spin, bracket, nop, settimer, yield, timer, sleep, then wake
 *               when there are 2 or more harts
 *
 * The NOP call is the cheapest kernel call: it only enters the kernel,
 * dispatches slot 0 (ksys_nop, kernel/core/priv.c) and returns. libc keeps
 * its stub hidden, so it is issued with a raw ecall on the private slot ABI,
 * as user-ptr-negative.c does.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/rtmux-core.h>
#include <sys/siginfo.h>
#include <sys/syspage.h>

#include "../../../internal/include/sys/calls.h"
#include "../outcome.h"
#include "edf-spin.h"

extern struct syspage_entry *_syspage_ptr;

#define N_SAMPLES 1000
#define WARMUP 32
#define MAX_HARTS 8
#define CTRL_PRIO 60
#define WORK_PRIO 50
#define WAKEE_PRIO 51
#define TIMER_NS 1000000ULL /* --timer and --sleep period, 1 ms */
#define WAKE_GUARD_NS 100000ULL
/* --harts gap histogram: one bin per rdtime step below HARTS_BINS - 1, the
 * last bin for everything at or above it. HARTS_BINS - 1 fits an addi
 * immediate, so the pass below has a fixed instruction count.
 */
#define HARTS_BINS 2048
#define HARTS_INNER 64
/* One --harts pass: li + HARTS_INNER * (addi, bnez) + 21 bookkeeping
 * instructions (see harts_spin()).
 */
#define HARTS_PASS_INSNS (1 + HARTS_INNER * 2 + 21)

static uint64_t rate; /* rdtime steps per second */
static uint64_t samples[N_SAMPLES + WARMUP];
static uint64_t sorted[N_SAMPLES];

static uint64_t cycles_per_sec(void)
{
    if (_syspage_ptr && _syspage_ptr->qtime.entry_off)
        return SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return 0;
}

static uint64_t ns_to_steps(uint64_t ns)
{
    return (ns / 1000000000ULL) * rate +
           (ns % 1000000000ULL) * rate / 1000000000ULL;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t av = *(const uint64_t *) a, bv = *(const uint64_t *) b;

    return (av > bv) - (av < bv);
}

/* Print the summary of samples[WARMUP .. WARMUP + N_SAMPLES). */
static void summary(const char *name)
{
    memcpy(sorted, samples + WARMUP, sizeof sorted);
    qsort(sorted, N_SAMPLES, sizeof sorted[0], cmp_u64);
    printf(
        "edf-spin: %s n=%d median_steps=%llu min_steps=%llu "
        "max_steps=%llu\n",
        name, N_SAMPLES, (unsigned long long) sorted[(N_SAMPLES - 1) / 2],
        (unsigned long long) sorted[0],
        (unsigned long long) sorted[N_SAMPLES - 1]);
}

static int pin_to_cpu(unsigned cpu)
{
    unsigned size = 1U;
    size_t bytes =
        sizeof(struct _thread_runmask) + 2U * size * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    unsigned *runmask;
    unsigned *inherit;
    unsigned mask = 0;
    int rc;

    if (!m)
        return -1;
    RMSK_SET(cpu, &mask);
    m->size = size;
    runmask = (unsigned *) (m + 1);
    inherit = runmask + size;
    runmask[0] = mask;
    inherit[0] = mask;
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    free(m);
    return rc;
}

static int set_fifo(int prio)
{
    struct sched_param sp = {.sched_priority = prio};

    if (__sched_set(0, 0, SCHED_FIFO, &sp) == -1) {
        fprintf(stderr, "edf-spin: __sched_set(FIFO %d): %s\n", prio,
                strerror(errno));
        return -1;
    }
    return 0;
}

/* Prio first, then pin, as sporadic-budget does: pinning at a low inherited
 * priority onto a busy hart could strand the thread.
 */
static int prio_then_pin(int prio, unsigned cpu)
{
    if (set_fifo(prio) != 0)
        return -1;
    if (pin_to_cpu(cpu) == -1) {
        fprintf(stderr, "edf-spin: pin to hart %u: %s\n", cpu, strerror(errno));
        return -1;
    }
    return 0;
}

/* Number of harts the main thread can be pinned to, then back on hart 0. */
static unsigned count_harts(void)
{
    unsigned n = 0;

    while (n < MAX_HARTS && pin_to_cpu(n) != -1)
        n++;
    (void) pin_to_cpu(0);
    return n;
}

static int sleep_ns(uint64_t ns)
{
    struct timespec ts = {
        .tv_sec = (time_t) (ns / 1000000000ULL),
        .tv_nsec = (long) (ns % 1000000000ULL),
    };

    while (nanosleep(&ts, &ts) != 0) {
        if (errno != EINTR)
            return -1;
    }
    return 0;
}

/* --spin: c_tick = (elapsed ns / 2^s - W) / ticks, with ticks the 1 ms ticks
 * in the window and W = passes * EDF_SPIN_OUTER_INSNS.
 */
static int probe_spin(void)
{
    uint64_t start, end, passes;

    start = edf_rdtime();
    edf_spin_until(start + rate, &passes);
    end = edf_rdtime();
    printf(
        "edf-spin: spin passes=%llu insns_per_pass=%d W=%llu "
        "elapsed_steps=%llu\n",
        (unsigned long long) passes, EDF_SPIN_OUTER_INSNS,
        (unsigned long long) (passes * EDF_SPIN_OUTER_INSNS),
        (unsigned long long) (end - start));
    return 0;
}

static int probe_bracket(void)
{
    for (int i = 0; i < N_SAMPLES + WARMUP; i++) {
        uint64_t t0, t1;

        __asm__ volatile("rdtime %0" : "=r"(t0));
        __asm__ volatile("rdtime %0" : "=r"(t1));
        samples[i] = t1 - t0;
    }
    summary("bracket");
    return 0;
}

static inline long kcall_nop(void)
{
    register long a7 __asm__("a7") = __KSYS_NOP;
    register long a0 __asm__("a0") = 0;

    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
    return a0;
}

static int probe_nop(void)
{
    for (int i = 0; i < N_SAMPLES + WARMUP; i++) {
        uint64_t t0, t1;
        long rc;

        __asm__ volatile("rdtime %0" : "=r"(t0));
        rc = kcall_nop();
        __asm__ volatile("rdtime %0" : "=r"(t1));
        if (rc < 0) {
            printf("edf-spin: FAIL nop returned %ld\n", rc);
            return -1;
        }
        samples[i] = t1 - t0;
    }
    summary("nop");
    return 0;
}

/* A timer that notifies a channel of this process, for --timer and
 * --settimer.
 */
struct note_timer {
    int chid;
    int coid;
    int id;
};

static int note_timer_open(struct note_timer *t)
{
    struct sigevent ev;

    t->chid = channel_create(0);
    if (t->chid == -1) {
        fprintf(stderr, "edf-spin: channel_create: %s\n", strerror(errno));
        return -1;
    }
    t->coid = connect_attach(0, getpid(), t->chid, RTMUX_SIDE_CHANNEL, 0);
    if (t->coid == -1) {
        fprintf(stderr, "edf-spin: connect_attach: %s\n", strerror(errno));
        return -1;
    }
    SIGEV_NOTIFICATION_INIT(&ev, t->coid, WORK_PRIO,
                            _NOTIFICATION_CODE_MINAVAIL, NULL);
    t->id = __timer_create(CLOCK_MONOTONIC, &ev);
    if (t->id == -1) {
        fprintf(stderr, "edf-spin: __timer_create: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static void note_timer_close(struct note_timer *t)
{
    struct _itimer off = {0, 0};

    (void) __timer_settime((timer_t) t->id, 0, &off, NULL);
    (void) __timer_destroy((timer_t) t->id);
    (void) __connect_detach((uint64_t) t->coid);
    (void) channel_destroy(t->chid);
}

/* --settimer: re-arm a one-shot timer 1 s ahead, so it never fires inside
 * the loop; each call replaces the pending expiry.
 */
static int probe_settimer(void)
{
    struct _itimer it = {1000000000ULL, 0};
    struct note_timer t;
    int rc = 0;

    if (note_timer_open(&t) != 0)
        return -1;
    for (int i = 0; i < N_SAMPLES + WARMUP; i++) {
        uint64_t t0, t1;
        int r;

        __asm__ volatile("rdtime %0" : "=r"(t0));
        r = __timer_settime((timer_t) t.id, 0, &it, NULL);
        __asm__ volatile("rdtime %0" : "=r"(t1));
        if (r == -1) {
            printf("edf-spin: FAIL __timer_settime: %s\n", strerror(errno));
            rc = -1;
            break;
        }
        samples[i] = t1 - t0;
    }
    note_timer_close(&t);
    if (rc == 0)
        summary("settimer");
    return rc;
}

/* --timer: arm a 1 ms one-shot and wait for its notification, 1,000 times.
 * Measured in the instrumented run by the kcall summary; here it only
 * reports the wake lateness.
 */
static int probe_timer(void)
{
    struct _itimer it = {TIMER_NS, 0};
    struct note_timer t;
    struct _notification n;
    int rc = 0;

    if (note_timer_open(&t) != 0)
        return -1;
    for (int i = 0; i < N_SAMPLES + WARMUP; i++) {
        uint64_t t0, t1;

        t0 = edf_rdtime();
        if (__timer_settime((timer_t) t.id, 0, &it, NULL) == -1 ||
            msg_receive_notification(t.chid, &n, sizeof n, NULL) == -1) {
            printf("edf-spin: FAIL timer loop: %s\n", strerror(errno));
            rc = -1;
            break;
        }
        t1 = edf_rdtime();
        samples[i] = t1 - t0;
    }
    note_timer_close(&t);
    if (rc == 0)
        summary("timer");
    return rc;
}

static int probe_sleep(void)
{
    for (int i = 0; i < N_SAMPLES + WARMUP; i++) {
        uint64_t t0 = edf_rdtime();

        if (sleep_ns(TIMER_NS) != 0) {
            printf("edf-spin: FAIL nanosleep: %s\n", strerror(errno));
            return -1;
        }
        samples[i] = edf_rdtime() - t0;
    }
    summary("sleep");
    return 0;
}

/* --yield. Thread A stamps rdtime each time its sched_yield() returns; the
 * difference between two stamps is one round: A's yield call, the switch to
 * B, B's yield call and the switch back.
 */
static atomic_int yield_b_ready;
static atomic_int yield_stop;
static atomic_int yield_failed;

static void *yield_a(void *arg)
{
    uint64_t prev;

    (void) arg;
    if (prio_then_pin(WORK_PRIO, 0) != 0) {
        atomic_store(&yield_failed, 1);
        atomic_store(&yield_stop, 1);
        return NULL;
    }
    while (!atomic_load(&yield_b_ready) && !atomic_load(&yield_failed))
        sched_yield();
    prev = edf_rdtime();
    for (int i = 0; i < N_SAMPLES + WARMUP; i++) {
        uint64_t now;

        sched_yield();
        now = edf_rdtime();
        samples[i] = now - prev;
        prev = now;
    }
    atomic_store(&yield_stop, 1);
    return NULL;
}

static void *yield_b(void *arg)
{
    (void) arg;
    if (prio_then_pin(WORK_PRIO, 0) != 0) {
        atomic_store(&yield_failed, 1);
        return NULL;
    }
    atomic_store(&yield_b_ready, 1);
    while (!atomic_load(&yield_stop))
        sched_yield();
    return NULL;
}

static int probe_yield(void)
{
    pthread_t a, b;

    atomic_store(&yield_b_ready, 0);
    atomic_store(&yield_stop, 0);
    atomic_store(&yield_failed, 0);
    if (pthread_create(&a, NULL, yield_a, NULL) != EOK)
        return -1;
    if (pthread_create(&b, NULL, yield_b, NULL) != EOK) {
        atomic_store(&yield_failed, 1);
        (void) pthread_join(a, NULL);
        return -1;
    }
    (void) pthread_join(a, NULL);
    (void) pthread_join(b, NULL);
    if (atomic_load(&yield_failed)) {
        printf("edf-spin: FAIL yield setup\n");
        return -1;
    }
    summary("yield-round");
    return 0;
}

/* --wake. The wakee on hart 1 publishes the round it is about to wait for
 * and blocks in sem_wait(); the waker on hart 0 sees it, spins a guard so
 * the wakee is blocked, stamps rdtime just before sem_post() and waits for
 * the wakee to echo the round. The wakee stamps rdtime as its first action
 * after sem_wait() returns. Both stamps read the same mtime.
 */
static sem_t wake_sem;
static atomic_uint_least64_t wake_ready; /* round the wakee waits for, +1 */
static atomic_uint_least64_t wake_done;  /* round the wakee finished, +1 */
static atomic_int wake_failed;
static uint64_t wake_post[N_SAMPLES + WARMUP];
static uint64_t wake_got[N_SAMPLES + WARMUP];

static void *wake_wakee(void *arg)
{
    (void) arg;
    if (prio_then_pin(WAKEE_PRIO, 1) != 0) {
        atomic_store(&wake_failed, 1);
        return NULL;
    }
    for (uint64_t r = 0; r < N_SAMPLES + WARMUP; r++) {
        atomic_store(&wake_ready, r + 1);
        if (sem_wait(&wake_sem) != 0) {
            atomic_store(&wake_failed, 1);
            return NULL;
        }
        wake_got[r] = edf_rdtime();
        atomic_store(&wake_done, r + 1);
    }
    return NULL;
}

static void *wake_waker(void *arg)
{
    uint64_t guard = ns_to_steps(WAKE_GUARD_NS), passes;

    (void) arg;
    if (prio_then_pin(WORK_PRIO, 0) != 0) {
        atomic_store(&wake_failed, 1);
        return NULL;
    }
    for (uint64_t r = 0; r < N_SAMPLES + WARMUP; r++) {
        while (atomic_load(&wake_ready) != r + 1)
            if (atomic_load(&wake_failed))
                return NULL;
        edf_spin_until(edf_rdtime() + guard, &passes);
        wake_post[r] = edf_rdtime();
        if (sem_post(&wake_sem) != 0) {
            atomic_store(&wake_failed, 1);
            return NULL;
        }
        while (atomic_load(&wake_done) != r + 1)
            if (atomic_load(&wake_failed))
                return NULL;
    }
    return NULL;
}

static int probe_wake(void)
{
    pthread_t wakee, waker;

    if (sem_init(&wake_sem, 0, 0) != 0) {
        printf("edf-spin: FAIL sem_init: %s\n", strerror(errno));
        return -1;
    }
    atomic_store(&wake_ready, 0);
    atomic_store(&wake_done, 0);
    atomic_store(&wake_failed, 0);
    if (pthread_create(&wakee, NULL, wake_wakee, NULL) != EOK)
        return -1;
    if (pthread_create(&waker, NULL, wake_waker, NULL) != EOK) {
        atomic_store(&wake_failed, 1);
        (void) sem_post(&wake_sem);
        (void) pthread_join(wakee, NULL);
        return -1;
    }
    (void) pthread_join(waker, NULL);
    if (atomic_load(&wake_failed))
        (void) sem_post(&wake_sem);
    (void) pthread_join(wakee, NULL);
    (void) sem_destroy(&wake_sem);
    if (atomic_load(&wake_failed)) {
        printf("edf-spin: FAIL wake loop\n");
        return -1;
    }
    for (int i = 0; i < N_SAMPLES + WARMUP; i++)
        samples[i] = wake_got[i] - wake_post[i];
    summary("wake");
    return 0;
}

/* --harts. One thread per hart; all start on one gate and each spins its own
 * 1 s window. A pass is HARTS_PASS_INSNS instructions with no branch other
 * than the loop branches: the gap since the previous rdtime goes into a
 * histogram bin (clamped to the last bin) and the running maximum, both
 * without a branch, so every pass executes the same instructions.
 */
struct hart_result {
    uint64_t passes;
    uint64_t window;
    uint64_t max_gap;
    uint32_t hist[HARTS_BINS];
};

static struct hart_result harts_res[MAX_HARTS];
static atomic_int harts_ready;
static atomic_int harts_gate;
static atomic_int harts_failed;

static void harts_spin(struct hart_result *res)
{
    uint64_t start = edf_rdtime(), end = start + rate;
    uint64_t n = 0, prev = start, max = 0;
    uint64_t inner, now, gap, lim, mask, idx, val;

    __asm__ volatile(
        "1: li %[inner], %[ninner]\n"
        "2: addi %[inner], %[inner], -1\n"
        "   bnez %[inner], 2b\n"
        "   rdtime %[now]\n"
        "   sub %[gap], %[now], %[prev]\n"
        "   mv %[prev], %[now]\n"
        "   li %[lim], %[last]\n"
        "   sltu %[mask], %[gap], %[lim]\n"
        "   neg %[mask], %[mask]\n"
        "   sub %[idx], %[gap], %[lim]\n"
        "   and %[idx], %[idx], %[mask]\n"
        "   add %[idx], %[idx], %[lim]\n"
        "   slli %[idx], %[idx], 2\n"
        "   add %[idx], %[idx], %[hist]\n"
        "   lw %[val], 0(%[idx])\n"
        "   addi %[val], %[val], 1\n"
        "   sw %[val], 0(%[idx])\n"
        "   sltu %[mask], %[max], %[gap]\n"
        "   neg %[mask], %[mask]\n"
        "   xor %[val], %[gap], %[max]\n"
        "   and %[val], %[val], %[mask]\n"
        "   xor %[max], %[max], %[val]\n"
        "   addi %[n], %[n], 1\n"
        "   bltu %[now], %[end], 1b\n"
        : [n] "+r"(n), [prev] "+r"(prev), [max] "+r"(max), [inner] "=&r"(inner),
          [now] "=&r"(now), [gap] "=&r"(gap), [lim] "=&r"(lim),
          [mask] "=&r"(mask), [idx] "=&r"(idx), [val] "=&r"(val)
        : [hist] "r"(res->hist), [end] "r"(end), [ninner] "i"(HARTS_INNER),
          [last] "i"(HARTS_BINS - 1)
        : "memory");
    res->passes = n;
    res->window = prev - start;
    res->max_gap = max;
}

static void *harts_thread(void *arg)
{
    unsigned h = (unsigned) (uintptr_t) arg;

    if (prio_then_pin(WORK_PRIO, h) != 0) {
        atomic_store(&harts_failed, 1);
        atomic_fetch_add(&harts_ready, 1);
        return NULL;
    }
    atomic_fetch_add(&harts_ready, 1);
    while (!atomic_load(&harts_gate))
        ;
    harts_spin(&harts_res[h]);
    return NULL;
}

/* Smallest gap g such that at least 99% of the gaps are <= g. */
static uint64_t harts_p99(const struct hart_result *r)
{
    uint64_t need = (r->passes * 99 + 99) / 100, seen = 0;

    for (unsigned b = 0; b < HARTS_BINS; b++) {
        seen += r->hist[b];
        if (seen >= need)
            return b;
    }
    return HARTS_BINS - 1;
}

static int probe_harts(unsigned nharts)
{
    pthread_t tid[MAX_HARTS];

    memset(harts_res, 0, sizeof harts_res);
    atomic_store(&harts_ready, 0);
    atomic_store(&harts_gate, 0);
    atomic_store(&harts_failed, 0);
    /* A new thread starts on hart 0, the controller's hart. The hart-0
     * thread busy-waits on the gate there, so it is created last: before
     * it, every other thread must already have moved to its own hart, or it
     * would wait behind the hart-0 thread and never reach the gate.
     */
    for (unsigned k = 1; k <= nharts; k++) {
        unsigned h = k % nharts;

        if (pthread_create(&tid[h], NULL, harts_thread,
                           (void *) (uintptr_t) h) != EOK) {
            printf("edf-spin: FAIL harts pthread_create\n");
            /* Release the threads already waiting, so they do not spin
             * forever.
             */
            atomic_store(&harts_gate, 1);
            return -1;
        }
        while (atomic_load(&harts_ready) < (int) k)
            (void) sleep_ns(5000000ULL);
    }
    atomic_store(&harts_gate, 1);
    for (unsigned h = 0; h < nharts; h++)
        (void) pthread_join(tid[h], NULL);
    if (atomic_load(&harts_failed)) {
        printf("edf-spin: FAIL harts setup\n");
        return -1;
    }
    for (unsigned h = 0; h < nharts; h++) {
        const struct hart_result *r = &harts_res[h];

        printf(
            "edf-spin: hart harts=%u hart=%u passes=%llu "
            "insns_per_pass=%d window_steps=%llu max_gap_steps=%llu "
            "p99_gap_steps=%llu%s\n",
            nharts, h, (unsigned long long) r->passes, HARTS_PASS_INSNS,
            (unsigned long long) r->window, (unsigned long long) r->max_gap,
            (unsigned long long) harts_p99(r),
            harts_p99(r) == HARTS_BINS - 1 ? " p99_clamped=1" : "");
        if (r->passes == 0) {
            printf("edf-spin: FAIL hart %u made no pass\n", h);
            return -1;
        }
    }
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: edf-spin --spin|--bracket|--nop|--settimer|--yield|"
            "--wake|--timer|--sleep|--harts|--calib ...\n");
}

int main(int argc, char **argv)
{
    unsigned nharts;
    int rc = 0;

    rate = cycles_per_sec();
    if (rate == 0) {
        printf("edf-spin: SKIP counter rate unavailable\n");
        return TC_EXIT_SKIP;
    }
    if (argc < 2) {
        usage();
        return EXIT_FAILURE;
    }
    /* The controller sits above every worker on hart 0, so it is never
     * stranded behind one; it blocks in join or sleep while they run.
     */
    if (set_fifo(CTRL_PRIO) != 0)
        return EXIT_FAILURE;
    nharts = count_harts();
    if (nharts == 0) {
        printf("edf-spin: FAIL cannot pin to hart 0\n");
        return EXIT_FAILURE;
    }
    printf("edf-spin: timebase_hz=%llu harts=%u\n", (unsigned long long) rate,
           nharts);
    fflush(stdout);

    for (int i = 1; i < argc && rc == 0; i++) {
        const char *a = argv[i];
        int calib = !strcmp(a, "--calib");

        if (calib || !strcmp(a, "--spin"))
            rc |= probe_spin();
        if (rc == 0 && (calib || !strcmp(a, "--bracket")))
            rc |= probe_bracket();
        if (rc == 0 && (calib || !strcmp(a, "--nop")))
            rc |= probe_nop();
        if (rc == 0 && (calib || !strcmp(a, "--settimer")))
            rc |= probe_settimer();
        if (rc == 0 && (calib || !strcmp(a, "--yield")))
            rc |= probe_yield();
        if (rc == 0 && (calib || !strcmp(a, "--timer")))
            rc |= probe_timer();
        if (rc == 0 && (calib || !strcmp(a, "--sleep")))
            rc |= probe_sleep();
        if (rc == 0 && (calib || !strcmp(a, "--wake"))) {
            if (nharts >= 2)
                rc |= probe_wake();
            else if (!calib) {
                printf("edf-spin: SKIP --wake needs 2 harts\n");
                return TC_EXIT_SKIP;
            } else
                printf("edf-spin: wake skipped, 1 hart\n");
        }
        if (rc == 0 && !strcmp(a, "--harts"))
            rc |= probe_harts(nharts);
        if (!calib && strcmp(a, "--spin") && strcmp(a, "--bracket") &&
            strcmp(a, "--nop") && strcmp(a, "--settimer") &&
            strcmp(a, "--yield") && strcmp(a, "--timer") &&
            strcmp(a, "--sleep") && strcmp(a, "--wake") &&
            strcmp(a, "--harts")) {
            usage();
            return EXIT_FAILURE;
        }
        fflush(stdout);
    }
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
