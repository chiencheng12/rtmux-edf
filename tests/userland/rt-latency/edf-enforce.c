/*
 * edf-enforce - budget enforcement cases of the opt-in EDF class (EDF Task G,
 * step 9; docs/edf-design.md, Enforcement). Run on one hart (CPUS=1) with
 * rtmux.icount= set, as mode edf-enforce does.
 *
 * Each case runs in fresh threads pinned to hart 0 (a reservation stays with
 * its thread) and prints "edf-enforce: CASE PASS" or "edf-enforce: CASE FAIL"
 * with its measured values:
 *
 *   user-expiry       a job spins in user mode past its budget: it stops
 *                     within one tick of Q and runs again at its next release
 *   readiov-expiry    the budget runs out inside one large msg_readiov call:
 *                     the job stops when the call returns, within
 *                     (c_kmax + c_tick) * 2^s of Q, c_kmax being the longest
 *                     call measured here before the reservation is set
 *   back-to-back      Q is T minus 0.5 ms and the job never yields, so each
 *                     depletion is followed at once by the next release: every
 *                     period starts one job, on time
 *   stale-timer       each job blocks in nanosleep across the expiry armed when
 *                     it started, or yields before it: the stale expiry
 *                     throttles nothing
 *   teardown          a thread exits, or leaves the class, with its expiry
 *                     armed: nothing is throttled later and the hart's
 *                     utilization is back (a 0.9 reservation is admitted and
 *                     runs)
 *   release-off-tick  a reservation whose period is not a multiple of the tick
 *                     is released while a FIFO thread runs on the hart: each job
 *                     starts well within one tick of its release
 *   exact-budget      a job that spins exactly C instructions, with Q = C',
 *                     completes with 0 throttles
 *
 * The preempted exact-budget case is judged in Task H, step 7. Q is computed
 * here as the kernel computes it, from the same cost table
 * (kernel/sched/edf-costs.h) and docs/edf-design.md, Admission.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/rtmux-core.h>
#include <sys/syspage.h>

#include "../../../kernel/sched/edf-costs.h"
#include "edf-spin.h"

#define US 1000ULL
#define MS 1000000ULL
#define TICK_NS MS         /* the kernel's tick, EDF_TICK_NS */
#define STEP_NS 100ULL     /* one rdtime step at 10 MHz, EDF_STEP_NS */
#define MAX_SEGS 64
/* A pause longer than this in a spin is a throttle or a preemption, not an
 * interrupt: the largest tick or switch path is a few microseconds at shift 1
 * and eight times that at shift 3.
 */
#define GAP_NS (200ULL * US)
/* Latest start of a job after its release when nothing else is runnable: the
 * kernel's release and switch path. Fixed, well under one tick.
 */
#define START_TOL_NS (200ULL * US)
#define NOT_EARLY_STEPS 2 /* slack for the release base */
#define FIFO_MAIN 20
#define FIFO_HOG 15
#define FIFO_SENDER 18
#define READIOV_LEN (64u << 20)
#define RECEIVE_TIMEOUT_NS 5000000000ULL

static uint64_t rate; /* rdtime steps per second */
static unsigned shift = 1;
static unsigned harts = 1;

static uint64_t cycles_per_sec(void)
{
    if (_syspage_ptr && _syspage_ptr->qtime.entry_off)
        return SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return 0;
}

static uint64_t steps_to_ns(uint64_t steps)
{
    return (steps / rate) * 1000000000ULL +
           (steps % rate) * 1000000000ULL / rate;
}

static uint64_t ns_to_steps(uint64_t ns)
{
    return (ns / 1000000000ULL) * rate +
           (ns % 1000000000ULL) * rate / 1000000000ULL;
}

/* Signed difference a - b in ns, for printing lateness that may be negative. */
static long long diff_ns(uint64_t a, uint64_t b)
{
    return a >= b ? (long long) steps_to_ns(a - b)
                  : -(long long) steps_to_ns(b - a);
}

/* The icount shift from rtmux.icount= on the kernel command line. */
static int read_shift(void)
{
    char buf[512];
    const char *p;
    FILE *f = fopen("/sys/cmdline", "r");
    size_t n;

    if (!f)
        return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    p = strstr(buf, "rtmux.icount=");
    if (!p)
        return -1;
    return atoi(p + strlen("rtmux.icount="));
}

/* Spin exactly ns of virtual time worth of instructions at the shift. */
static void spin_insns_ns(uint64_t ns)
{
    uint64_t iters = (ns >> shift) / EDF_SPIN_INSNS_PER_ITER;

    if (iters)
        edf_spin_iters(iters);
}

/* Set the calling thread's runmask (and the inherited one) to mask. */
static int set_runmask(unsigned mask)
{
    size_t bytes = sizeof(struct _thread_runmask) + 2U * sizeof(unsigned);
    struct _thread_runmask *m = calloc(1U, bytes);
    unsigned *runmask;
    int rc;

    if (!m)
        return -1;
    m->size = 1U;
    runmask = (unsigned *) (m + 1);
    runmask[0] = mask;
    runmask[1] = mask;
    rc = thread_ctl(RTMUX_TCTL_RUNMASK_GET_AND_SET_INHERIT, m);
    free(m);
    return rc;
}

static int set_fifo(int prio)
{
    struct sched_param sp;

    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    return __sched_set(0, 0, SCHED_FIFO, &sp) == -1 ? errno : 0;
}

/* SCHED_EDF with budget c and period t (ns). Returns 0 or the errno. */
static int edf_set(uint64_t c, uint64_t t)
{
    struct sched_param sp;

    memset(&sp, 0, sizeof sp);
    SCHED_EDF_BUDGET(&sp).tv_sec = (time_t) (c / 1000000000ULL);
    SCHED_EDF_BUDGET(&sp).tv_nsec = (long) (c % 1000000000ULL);
    SCHED_EDF_PERIOD(&sp).tv_sec = (time_t) (t / 1000000000ULL);
    SCHED_EDF_PERIOD(&sp).tv_nsec = (long) (t % 1000000000ULL);
    return __sched_set(0, 0, SCHED_EDF, &sp) == -1 ? errno : 0;
}

/* The calling thread's throttle count, or -1 if it holds no reservation. */
static int edf_throttles(void)
{
    struct sched_param sp;

    memset(&sp, 0, sizeof sp);
    if (__sched_get(0, 0, &sp) != SCHED_EDF)
        return -1;
    return SCHED_EDF_THROTTLES(&sp);
}

/* Pin to hart 0 and register (c, t). Returns 0 or the errno. */
static int join_hart0(uint64_t c, uint64_t t)
{
    if (set_runmask(1U) == -1)
        return errno ? errno : EINVAL;
    return edf_set(c, t);
}

/* Q of a reservation (c, t) alone on its hart, as kernel/sched/edf.c computes
 * it: C + (ceil(C / tick) c_tick + (1 + P)(c_cs + c_settimer) + 2 c_sys) 2^s
 * r_1 / r_m, rounded up to an rdtime step; P = 0 with no other reservation.
 * Returns 0 when the table has no row for the shift or hart count.
 */
static uint64_t q_alone(uint64_t c)
{
    const struct edf_costs *k = NULL;
    uint32_t milli = 0;
    uint64_t instr, ns;

    for (size_t i = 0; i < sizeof edf_cost_table / sizeof edf_cost_table[0];
         i++)
        if (edf_cost_table[i].shift == (int) shift)
            k = &edf_cost_table[i];
    for (size_t i = 0; i < sizeof edf_rate_table / sizeof edf_rate_table[0];
         i++)
        if (edf_rate_table[i].harts == harts)
            milli = edf_rate_table[i].milli;
    if (!k || !milli)
        return 0;
    instr = (c + TICK_NS - 1) / TICK_NS * k->c_tick +
            ((uint64_t) k->c_cs + k->c_settimer) + 2ULL * k->c_sys;
    ns = ((instr << shift) * milli + 999) / 1000;
    ns += c;
    return (ns + STEP_NS - 1) / STEP_NS * STEP_NS;
}

/* c_tick * 2^s * r_1 / r_m in ns, for the overrun bound. */
static uint64_t tick_cost_ns(void)
{
    for (size_t i = 0; i < sizeof edf_cost_table / sizeof edf_cost_table[0];
         i++)
        if (edf_cost_table[i].shift == (int) shift)
            return ((uint64_t) edf_cost_table[i].c_tick << shift) * harts;
    return 0;
}

/* Spin until rdtime reaches until and record the stretches in which the
 * thread ran without a pause longer than GAP_NS: each starts at the first
 * read after a pause and ends at the last read before one.
 */
struct segs {
    unsigned n;
    uint64_t start[MAX_SEGS];
    uint64_t end[MAX_SEGS];
};

static void spin_segments(uint64_t until, struct segs *s)
{
    uint64_t gap = ns_to_steps(GAP_NS);
    uint64_t prev = edf_rdtime(), now;

    s->n = 1;
    s->start[0] = prev;
    for (;;) {
        now = edf_rdtime();
        if (now - prev > gap) {
            s->end[s->n - 1] = prev;
            if (s->n == MAX_SEGS)
                return;
            s->start[s->n++] = now;
        }
        prev = now;
        if (now >= until)
            break;
    }
    s->end[s->n - 1] = prev;
}

/* Run fn in a new thread and return its int result (1 = pass). */
static int in_thread(void *(*fn)(void *), void *arg)
{
    pthread_t thr;
    void *ret = NULL;

    if (pthread_create(&thr, NULL, fn, arg) != 0)
        return 0;
    if (pthread_join(thr, &ret) != 0)
        return 0;
    return ret != NULL;
}

#define PASS_PTR ((void *) 1)

static void report(const char *name, int ok)
{
    printf("edf-enforce: %s %s\n", name, ok ? "PASS" : "FAIL");
    fflush(stdout);
}

/* user-expiry: C = 1 ms, T = 10 ms, the job spins and never yields. */
#define UE_C (1 * MS)
#define UE_T (10 * MS)
#define UE_JOBS 6

static void *case_user_expiry(void *arg)
{
    struct segs s;
    uint64_t q = q_alone(UE_C), t_steps = ns_to_steps(UE_T);
    long long worst_over = -1000000000LL, least_over = 1000000000LL;
    long long worst_late = 0;
    unsigned early = 0;
    int err, thr, ok;

    (void) arg;
    err = join_hart0(UE_C, UE_T);
    if (err) {
        printf("edf-enforce: user-expiry register: %d\n", err);
        return NULL;
    }
    /* Until the middle of job UE_JOBS + 1: segments 0..UE_JOBS are whole. */
    spin_segments(edf_rdtime() + ns_to_steps(UE_JOBS * UE_T + UE_C / 2), &s);
    thr = edf_throttles();
    for (unsigned j = 0; j + 1 < s.n; j++) {
        long long over = diff_ns(s.end[j], s.start[j]) - (long long) q;
        long long late = diff_ns(s.start[j], s.start[0] + j * t_steps);

        if (over > worst_over)
            worst_over = over;
        if (over < least_over)
            least_over = over;
        if (s.start[j] + NOT_EARLY_STEPS < s.start[0] + j * t_steps)
            early++;
        if (late > worst_late)
            worst_late = late;
    }
    /* A job never runs past Q by a tick, and is not cut short either: its run
     * misses only the kernel time charged before its first read.
     */
    ok = s.n == UE_JOBS + 1 && worst_over < (long long) TICK_NS &&
         least_over > -(long long) START_TOL_NS && early == 0 &&
         worst_late <= (long long) START_TOL_NS && thr >= UE_JOBS;
    printf("edf-enforce: user-expiry Q_ns=%llu jobs=%u throttles=%d "
           "overrun_ns=%lld..%lld worst_start_late_ns=%lld early=%u\n",
           (unsigned long long) q, s.n - 1, thr, least_over, worst_over,
           worst_late, early);
    report("user-expiry", ok);
    return ok ? PASS_PTR : NULL;
}

/* readiov-expiry: one 64 MiB message walked by msg_readiov, as
 * check_readiov_large() in ipc-roundtrip.c walks it.
 */
#define RE_C (1 * MS)
#define RE_T (10 * MS)
#define RE_JOBS 5

struct re_ctx {
    int chid;
    iov_t siov;
    int rc;
};

static void *re_sender(void *arg)
{
    struct re_ctx *ctx = arg;
    int coid;

    ctx->rc = -1;
    coid = connect_attach((uint32_t) 0, 0, ctx->chid, RTMUX_SIDE_CHANNEL, 0);
    if (coid == -1)
        return NULL;
    if (msg_sendv(coid, &ctx->siov, 1, NULL, 0) != -1)
        ctx->rc = 0;
    (void) __connect_detach((uint64_t) coid);
    return NULL;
}

/* One call of the walk from *covered (wrapping at the end), timed. Returns the
 * call's duration in steps through *dt and its start through *t0, or -1.
 */
static int re_call(int rcvid,
                   iov_t *piov,
                   int parts,
                   size_t *covered,
                   uint64_t *t0,
                   uint64_t *dt)
{
    int n;

    if (*covered >= READIOV_LEN)
        *covered = 0;
    *t0 = edf_rdtime();
    n = msg_readiov(rcvid, piov, parts, (int) *covered, RTMUX_READIOV_SEND,
                    NULL);
    *dt = edf_rdtime() - *t0;
    if (n <= 0)
        return -1;
    for (int i = 0; i < n; i++)
        *covered += GETIOVLEN(&piov[i]);
    return 0;
}

static void *case_readiov_expiry(void *arg)
{
    struct re_ctx ctx;
    const int parts = (int) (READIOV_LEN / __PAGESIZE);
    struct _msg_info info;
    uint64_t q = q_alone(RE_C), gap = ns_to_steps(GAP_NS);
    uint64_t max_call = 0, t0, dt, end, seg_start, prev_end;
    uint64_t bound;
    long long worst_over = -1000000000LL;
    unsigned jobs = 0, in_call = 0, calls = 0;
    size_t covered = 0;
    pthread_t tid;
    iov_t *piov;
    char *src, rbuf[1];
    int rcvid, err, thr, ok = 1;

    (void) arg;
    memset(&ctx, 0, sizeof ctx);
    src = mmap(NULL, READIOV_LEN, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANON, NOFD, 0);
    piov = malloc((size_t) parts * sizeof *piov);
    if (src == MAP_FAILED || !piov) {
        printf("edf-enforce: readiov-expiry no memory\n");
        return NULL;
    }
    for (size_t off = 0; off < READIOV_LEN; off += __PAGESIZE)
        src[off] = (char) (off / __PAGESIZE);
    if (set_runmask(1U) == -1 || (ctx.chid = channel_create(0)) == -1) {
        printf("edf-enforce: readiov-expiry setup: %s\n", strerror(errno));
        return NULL;
    }
    SETIOV(&ctx.siov, src, READIOV_LEN);
    if (pthread_create(&tid, NULL, re_sender, &ctx) != 0) {
        printf("edf-enforce: readiov-expiry pthread_create\n");
        return NULL;
    }
    (void) __timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, NULL,
                           &(const uint64_t){RECEIVE_TIMEOUT_NS}, NULL);
    rcvid = msg_receive(ctx.chid, rbuf, sizeof rbuf, &info);
    if (rcvid == -1) {
        printf("edf-enforce: readiov-expiry msg_receive: %s\n",
               strerror(errno));
        return NULL;
    }

    /* c_kmax: the longest call of two whole walks, before the reservation. */
    for (int walk = 0; walk < 2 && ok; walk++) {
        covered = 0;
        while (covered < READIOV_LEN) {
            if (re_call(rcvid, piov, parts, &covered, &t0, &dt) != 0) {
                ok = 0;
                break;
            }
            if (dt > max_call)
                max_call = dt;
            calls++;
        }
    }

    err = ok ? edf_set(RE_C, RE_T) : -1;
    if (err) {
        printf("edf-enforce: readiov-expiry register: %d\n", err);
        ok = 0;
    }

    /* Call after call. A call that returns more than GAP_NS later than a call
     * of its kind takes was stopped at its end: the throttle. The job that
     * ran up to it started at seg_start.
     */
    covered = 0;
    seg_start = prev_end = edf_rdtime();
    end = seg_start + ns_to_steps(RE_JOBS * RE_T + RE_C / 2);
    while (ok && prev_end < end && jobs < MAX_SEGS) {
        if (re_call(rcvid, piov, parts, &covered, &t0, &dt) != 0) {
            ok = 0;
            break;
        }
        if (t0 - prev_end > gap) {
            /* Stopped between calls, in user mode. */
            long long over = diff_ns(prev_end, seg_start) - (long long) q;

            if (over > worst_over)
                worst_over = over;
            jobs++;
            seg_start = t0;
        } else if (dt > max_call + gap) {
            /* Stopped at the end of this call: it began before Q ran out,
             * and the job could have run at most to t0 + max_call.
             */
            long long over =
                diff_ns(t0 + max_call, seg_start) - (long long) q;

            if (t0 < seg_start + ns_to_steps(q))
                in_call++;
            if (over > worst_over)
                worst_over = over;
            jobs++;
            seg_start = t0 + dt;
        } else {
            prev_end = t0 + dt;
            continue;
        }
        prev_end = seg_start;
    }
    thr = edf_throttles();
    (void) set_fifo(FIFO_MAIN);
    if (msg_reply(rcvid, 0, NULL, 0) == -1)
        ok = 0;
    (void) pthread_join(tid, NULL);
    (void) munmap(src, READIOV_LEN);
    free(piov);

    bound = steps_to_ns(max_call) + tick_cost_ns();
    ok = ok && ctx.rc == 0 && jobs >= RE_JOBS - 1 && in_call >= 1 &&
         worst_over <= (long long) bound && thr >= (int) jobs;
    printf("edf-enforce: readiov-expiry Q_ns=%llu c_kmax_ns=%llu calls=%u "
           "jobs=%u in_call=%u throttles=%d worst_overrun_ns=%lld "
           "bound_ns=%llu\n",
           (unsigned long long) q, (unsigned long long) steps_to_ns(max_call),
           calls, jobs, in_call, thr, worst_over, (unsigned long long) bound);
    report("readiov-expiry", ok);
    return ok ? PASS_PTR : NULL;
}

/* back-to-back: T = 5 ms and the largest C whose Q is at most T - 0.5 ms. */
#define BB_T (5 * MS)
#define BB_SLACK (500 * US)
#define BB_JOBS 10

static void *case_back_to_back(void *arg)
{
    struct segs s;
    uint64_t c = BB_T - BB_SLACK, q, t_steps = ns_to_steps(BB_T);
    long long worst_late = 0, worst_over = -1000000000LL;
    unsigned early = 0;
    int err, thr, ok;

    (void) arg;
    while (c > STEP_NS && (q = q_alone(c)) > BB_T - BB_SLACK)
        c -= STEP_NS;
    err = join_hart0(c, BB_T);
    if (err) {
        printf("edf-enforce: back-to-back register C=%llu: %d\n",
               (unsigned long long) c, err);
        return NULL;
    }
    spin_segments(edf_rdtime() + ns_to_steps(BB_JOBS * BB_T + BB_SLACK), &s);
    thr = edf_throttles();
    for (unsigned j = 0; j + 1 < s.n; j++) {
        long long late = diff_ns(s.start[j], s.start[0] + j * t_steps);
        long long over = diff_ns(s.end[j], s.start[j]) - (long long) q;

        if (s.start[j] + NOT_EARLY_STEPS < s.start[0] + j * t_steps)
            early++;
        if (late > worst_late)
            worst_late = late;
        if (over > worst_over)
            worst_over = over;
    }
    ok = s.n == BB_JOBS + 1 && early == 0 &&
         worst_late <= (long long) START_TOL_NS &&
         worst_over < (long long) TICK_NS && thr >= BB_JOBS;
    printf("edf-enforce: back-to-back C_ns=%llu Q_ns=%llu T_ns=%llu jobs=%u "
           "throttles=%d worst_start_late_ns=%lld worst_overrun_ns=%lld "
           "early=%u\n",
           (unsigned long long) c, (unsigned long long) q,
           (unsigned long long) BB_T, s.n - 1, thr, worst_late, worst_over,
           early);
    report("back-to-back", ok);
    return ok ? PASS_PTR : NULL;
}

/* stale-timer: C = 2 ms, T = 10 ms. Odd jobs spin 0.5 Q, sleep 2 ms across
 * the expiry armed at their start (start + Q), spin 0.3 Q and yield; even
 * jobs spin 0.3 Q and yield, leaving that expiry behind them.
 */
#define ST_C (2 * MS)
#define ST_T (10 * MS)
#define ST_SLEEP (2 * MS)
#define ST_JOBS 10

static void *case_stale_timer(void *arg)
{
    uint64_t q = q_alone(ST_C), start[ST_JOBS];
    uint64_t t_steps = ns_to_steps(ST_T);
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (long) ST_SLEEP};
    long long worst_late = 0;
    unsigned early = 0;
    int err, thr, ok;

    (void) arg;
    err = join_hart0(ST_C, ST_T);
    if (err) {
        printf("edf-enforce: stale-timer register: %d\n", err);
        return NULL;
    }
    for (unsigned j = 0; j < ST_JOBS; j++) {
        start[j] = edf_rdtime();
        if (j % 2) {
            spin_insns_ns(q / 2);
            while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
                ;
            spin_insns_ns(q * 3 / 10);
        } else {
            spin_insns_ns(q * 3 / 10);
        }
        sched_yield();
    }
    thr = edf_throttles();
    for (unsigned j = 1; j < ST_JOBS; j++) {
        long long late = diff_ns(start[j], start[0] + j * t_steps);

        if (start[j] + NOT_EARLY_STEPS < start[0] + j * t_steps)
            early++;
        if (late > worst_late)
            worst_late = late;
    }
    ok = thr == 0 && early == 0 && worst_late <= (long long) START_TOL_NS;
    printf("edf-enforce: stale-timer Q_ns=%llu jobs=%u throttles=%d "
           "worst_start_late_ns=%lld early=%u\n",
           (unsigned long long) q, ST_JOBS, thr, worst_late, early);
    report("stale-timer", ok);
    return ok ? PASS_PTR : NULL;
}

/* teardown: C = 1 ms, T = 10 ms. The holder spins 0.9 Q, so its expiry is
 * armed about 0.1 Q ahead, then exits or leaves the class.
 */
#define TD_C (1 * MS)
#define TD_T (10 * MS)
#define TD_BIG_C (8 * MS) /* utilization 0.8: refused if 0.1 is still held */
#define TD_WATCH (20 * MS)
#define TD_JOBS 3

static atomic_int td_mode; /* 0: exit, 1: leave the class (to SCHED_FIFO) */

static void *td_holder(void *arg)
{
    int err;

    (void) arg;
    err = join_hart0(TD_C, TD_T);
    if (err)
        return NULL;
    spin_insns_ns(q_alone(TD_C) * 9 / 10);
    if (atomic_load(&td_mode) == 1 && set_fifo(FIFO_MAIN) != 0)
        return NULL;
    return PASS_PTR;
}

static void *td_big(void *arg)
{
    int *thr = arg, err;

    err = join_hart0(TD_BIG_C, TD_T);
    if (err) {
        *thr = -100 - err;
        return NULL;
    }
    for (unsigned j = 0; j < TD_JOBS; j++) {
        spin_insns_ns(TD_BIG_C / 2);
        sched_yield();
    }
    *thr = edf_throttles();
    return PASS_PTR;
}

static int teardown_once(int mode)
{
    struct segs s;
    int big_thr = -1, held, big;
    long long worst_gap = 0;

    atomic_store(&td_mode, mode);
    held = in_thread(td_holder, NULL);
    /* This thread (FIFO, hart 0) runs across the stale expiry: no pause. */
    spin_segments(edf_rdtime() + ns_to_steps(TD_WATCH), &s);
    for (unsigned j = 1; j < s.n; j++) {
        long long g = diff_ns(s.start[j], s.end[j - 1]);

        if (g > worst_gap)
            worst_gap = g;
    }
    big = in_thread(td_big, &big_thr);
    printf("edf-enforce: teardown %s holder=%s pauses=%u worst_pause_ns=%lld "
           "big_admit=%s big_throttles=%d\n",
           mode ? "leave" : "exit", held ? "ok" : "fail", s.n - 1, worst_gap,
           big ? "OK" : "FAIL", big_thr);
    return held && s.n == 1 && big && big_thr == 0;
}

static void *case_teardown(void *arg)
{
    int ok;

    (void) arg;
    if (set_runmask(1U) == -1)
        return NULL;
    ok = teardown_once(0);
    ok = teardown_once(1) && ok;
    report("teardown", ok);
    return ok ? PASS_PTR : NULL;
}

/* release-off-tick: Y has T = 2.7 ms (not a multiple of the 1 ms tick) and
 * spins 0.1 ms per job while a FIFO thread spins on the hart all along.
 */
#define RT_C (300 * US)
#define RT_T (2700 * US)
#define RT_SPIN (100 * US)
#define RT_RUN (60 * MS)
#define RT_MAX 32
/* A release served only by the tick would start up to a tick late. */
#define RT_TOL_NS (100ULL * US)

static atomic_int rt_stop;
static uint64_t rt_start[RT_MAX];
static unsigned rt_jobs;
static int rt_err;

static void *rt_y(void *arg)
{
    uint64_t until;

    (void) arg;
    rt_err = join_hart0(RT_C, RT_T);
    if (rt_err)
        return NULL;
    until = edf_rdtime() + ns_to_steps(RT_RUN);
    while (rt_jobs < RT_MAX) {
        uint64_t now = edf_rdtime();

        if (now >= until)
            break;
        rt_start[rt_jobs++] = now;
        spin_insns_ns(RT_SPIN);
        sched_yield();
    }
    (void) set_fifo(FIFO_MAIN);
    atomic_store(&rt_stop, 1);
    return PASS_PTR;
}

static void *rt_hog(void *arg)
{
    (void) arg;
    if (set_runmask(1U) == -1 || set_fifo(FIFO_HOG) != 0)
        return NULL;
    while (!atomic_load(&rt_stop))
        edf_spin_iters(1000);
    return PASS_PTR;
}

static void *case_release_off_tick(void *arg)
{
    pthread_t y, hog;
    uint64_t t_steps = ns_to_steps(RT_T);
    long long worst_late = 0;
    unsigned early = 0;
    int ok;

    (void) arg;
    if (set_runmask(1U) == -1 || set_fifo(FIFO_MAIN) != 0)
        return NULL;
    atomic_store(&rt_stop, 0);
    rt_jobs = 0;
    /* Y first, at FIFO_MAIN, so it registers before the hog can run. */
    if (pthread_create(&y, NULL, rt_y, NULL) != 0)
        return NULL;
    while (rt_jobs == 0 && !rt_err)
        sched_yield();
    if (pthread_create(&hog, NULL, rt_hog, NULL) != 0)
        return NULL;
    pthread_join(y, NULL);
    pthread_join(hog, NULL);
    for (unsigned j = 1; j < rt_jobs; j++) {
        long long late = diff_ns(rt_start[j], rt_start[0] + j * t_steps);

        if (rt_start[j] + NOT_EARLY_STEPS < rt_start[0] + j * t_steps)
            early++;
        if (late > worst_late)
            worst_late = late;
    }
    ok = !rt_err && rt_jobs >= RT_RUN / RT_T - 1 && early == 0 &&
         worst_late <= (long long) RT_TOL_NS;
    printf("edf-enforce: release-off-tick T_ns=%llu jobs=%u "
           "worst_start_late_ns=%lld tol_ns=%llu early=%u err=%d\n",
           (unsigned long long) RT_T, rt_jobs, worst_late,
           (unsigned long long) RT_TOL_NS, early, rt_err);
    report("release-off-tick", ok);
    return ok ? PASS_PTR : NULL;
}

/* exact-budget: C = 1 ms, T = 10 ms, each job spins exactly C instructions. */
#define EB_C (1 * MS)
#define EB_T (10 * MS)
#define EB_JOBS 10

static void *case_exact_budget(void *arg)
{
    uint64_t start[EB_JOBS], end[EB_JOBS], longest = 0;
    int err, thr, ok;

    (void) arg;
    err = join_hart0(EB_C, EB_T);
    if (err) {
        printf("edf-enforce: exact-budget register: %d\n", err);
        return NULL;
    }
    for (unsigned j = 0; j < EB_JOBS; j++) {
        start[j] = edf_rdtime();
        spin_insns_ns(EB_C);
        end[j] = edf_rdtime();
        sched_yield();
    }
    thr = edf_throttles();
    for (unsigned j = 0; j < EB_JOBS; j++)
        if (end[j] - start[j] > longest)
            longest = end[j] - start[j];
    ok = thr == 0;
    printf("edf-enforce: exact-budget C_ns=%llu Q_ns=%llu jobs=%u "
           "longest_spin_ns=%llu throttles=%d\n",
           (unsigned long long) EB_C, (unsigned long long) q_alone(EB_C),
           EB_JOBS, (unsigned long long) steps_to_ns(longest), thr);
    report("exact-budget", ok);
    return ok ? PASS_PTR : NULL;
}

/* Harts this thread may be pinned to: the m of r_1 / r_m. */
static unsigned count_harts(void)
{
    unsigned n = 0;

    while (n < 8 && set_runmask(1U << n) != -1)
        n++;
    (void) set_runmask(1U);
    return n ? n : 1;
}

int main(void)
{
    static const struct {
        const char *name;
        void *(*fn)(void *);
    } cases[] = {
        {"user-expiry", case_user_expiry},
        {"readiov-expiry", case_readiov_expiry},
        {"back-to-back", case_back_to_back},
        {"stale-timer", case_stale_timer},
        {"teardown", case_teardown},
        {"release-off-tick", case_release_off_tick},
        {"exact-budget", case_exact_budget},
    };
    int s, failed = 0;

    rate = cycles_per_sec();
    s = read_shift();
    if (rate == 0 || s < 0) {
        printf("edf-enforce: needs a timebase and rtmux.icount=\n");
        return 1;
    }
    shift = (unsigned) s;
    /* The controller stays above the user threads it starts and blocks in
     * join while they run; every EDF job outranks it.
     */
    if (set_fifo(FIFO_MAIN) != 0)
        return 1;
    harts = count_harts();
    printf("edf-enforce: timebase_hz=%llu shift=%u harts=%u provisional=%d\n",
           (unsigned long long) rate, shift, harts, EDF_COSTS_PROVISIONAL);
    if (!q_alone(MS)) {
        printf("edf-enforce: no cost row for shift %u, %u harts\n", shift,
               harts);
        return 1;
    }
    fflush(stdout);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (!in_thread(cases[i].fn, NULL)) {
            failed++;
            /* A case that failed before its verdict line still gets one. */
        }
    printf("edf-enforce: %d of %zu cases failed\n", failed,
           sizeof cases / sizeof cases[0]);
    return failed ? 1 : 0;
}
