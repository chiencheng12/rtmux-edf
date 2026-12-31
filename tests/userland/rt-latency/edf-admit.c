/*
 * edf-admit - admission, validation and job cases of the opt-in EDF class
 * (EDF Task H; docs/edf-design.md). Run on one hart (CPUS=1) with
 * rtmux.icount= set, as mode edf-admit does.
 *
 * With no argument it runs the admission cases and prints one line per case,
 * "edf-admit: CASE RESULT", for tests/userland/rt-latency/edf-admit.expect.
 * Each case runs in a fresh thread pinned to hart 0, because a reservation
 * stays with its thread until the thread exits. So far:
 *
 *   q-gt-t        C > T                                  EINVAL
 *   two-harts     a runmask naming harts 0 and 1         EINVAL
 *   set-get       a get after a set returns C, T, hart   OK
 *   reject-keeps  a refused change leaves C and T as set OK
 *   nine          eight of utilization 0.1, then a ninth ENOSPC
 *
 * "--release" instead checks the job mechanism (Task G, step G2) and prints
 * "edf-release:" lines. Two reservations on hart 0, X (T = 10 ms) and Y
 * (T = 4 ms), each run a fixed number of instructions per job and end the job
 * with sched_yield(). Every job must start within EDF_RELEASE_TOL_NS of its
 * release and finish by its deadline: no budget is enforced yet, and the two
 * use about a quarter of the hart.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/rtmux-core.h>
#include <sys/syspage.h>

#include "edf-spin.h"

#define MS 1000000L

/* Latest start of a job after its release: one job of the other reservation
 * (Y's 0.5 ms can run first when both release together) plus the kernel's
 * release and switch path. Fixed, not calibrated: this is a smoke check.
 */
#define EDF_RELEASE_TOL_NS 1000000ULL

#define RELEASE_RUN_NS (200ULL * MS) /* how long --release runs */
#define MAX_JOBS 64

static uint64_t rate; /* rdtime steps per second */

static uint64_t cycles_per_sec(void)
{
    if (_syspage_ptr && _syspage_ptr->qtime.entry_off)
        return SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return 0;
}

/* rdtime steps to ns without a 128-bit divide. */
static uint64_t steps_to_ns(uint64_t steps)
{
    return (steps / rate) * 1000000000ULL +
           (steps % rate) * 1000000000ULL / rate;
}

/* Instructions per ns at the icount shift, for the spin demand. */
static unsigned icount_shift = 1;

static void spin_ns(uint64_t ns)
{
    uint64_t insns = ns >> icount_shift;

    edf_spin_iters(insns / EDF_SPIN_INSNS_PER_ITER + 1);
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

/* Ask for SCHED_EDF with budget c and period t (ns) on the calling thread.
 * Returns 0 or the errno.
 */
static int edf_set(long c, long t)
{
    struct sched_param sp;

    memset(&sp, 0, sizeof(sp));
    SCHED_EDF_BUDGET(&sp).tv_sec = c / 1000000000L;
    SCHED_EDF_BUDGET(&sp).tv_nsec = c % 1000000000L;
    SCHED_EDF_PERIOD(&sp).tv_sec = t / 1000000000L;
    SCHED_EDF_PERIOD(&sp).tv_nsec = t % 1000000000L;
    if (__sched_set(0, 0, SCHED_EDF, &sp) == -1)
        return errno;
    return 0;
}

/* Read back C and T (ns) and the hart. Returns the policy, or -1. */
static int edf_get(long *c, long *t, int *hart)
{
    struct sched_param sp;
    int policy;

    memset(&sp, 0, sizeof(sp));
    policy = __sched_get(0, 0, &sp);
    if (policy == -1)
        return -1;
    *c = SCHED_EDF_BUDGET(&sp).tv_sec * 1000000000L +
         SCHED_EDF_BUDGET(&sp).tv_nsec;
    *t = SCHED_EDF_PERIOD(&sp).tv_sec * 1000000000L +
         SCHED_EDF_PERIOD(&sp).tv_nsec;
    *hart = SCHED_EDF_HART(&sp);
    return policy;
}

static const char *err_name(int err)
{
    switch (err) {
    case 0:
        return "OK";
    case EINVAL:
        return "EINVAL";
    case EBUSY:
        return "EBUSY";
    case ENOSPC:
        return "ENOSPC";
    case EPERM:
        return "EPERM";
    default:
        return "OTHER";
    }
}

/* Run fn in a new thread and return what it returns (a result string). */
static const char *in_thread(void *(*fn)(void *), void *arg)
{
    pthread_t thr;
    void *ret = NULL;

    if (pthread_create(&thr, NULL, fn, arg) != 0)
        return "SETUP-FAIL";
    if (pthread_join(thr, &ret) != 0 || !ret)
        return "SETUP-FAIL";
    return ret;
}

static void *case_q_gt_t(void *arg)
{
    (void) arg;
    if (set_runmask(1U) == -1)
        return "SETUP-FAIL";
    return (void *) err_name(edf_set(20 * MS, 10 * MS));
}

static void *case_two_harts(void *arg)
{
    (void) arg;
    if (set_runmask(3U) == -1)
        return "SETUP-FAIL";
    return (void *) err_name(edf_set(1 * MS, 10 * MS));
}

static void *case_set_get(void *arg)
{
    long c, t;
    int hart, err;

    (void) arg;
    if (set_runmask(1U) == -1)
        return "SETUP-FAIL";
    if ((err = edf_set(1 * MS, 10 * MS)) != 0)
        return (void *) err_name(err);
    if (edf_get(&c, &t, &hart) != SCHED_EDF || c != 1 * MS || t != 10 * MS ||
        hart != 0)
        return "MISMATCH";
    return "OK";
}

/* A change refused for being invalid (C > T) or for not fitting (Q > T: C = T
 * plus the costs) leaves the admitted C and T.
 */
static void *case_reject_keeps(void *arg)
{
    long c, t;
    int hart, err;

    (void) arg;
    if (set_runmask(1U) == -1)
        return "SETUP-FAIL";
    if ((err = edf_set(1 * MS, 10 * MS)) != 0)
        return (void *) err_name(err);
    if (edf_set(20 * MS, 10 * MS) != EINVAL ||
        edf_set(10 * MS, 10 * MS) != EBUSY)
        return "NOT-REFUSED";
    if (edf_get(&c, &t, &hart) != SCHED_EDF || c != 1 * MS || t != 10 * MS)
        return "CHANGED";
    return "OK";
}

/* nine: each holder admits C = 1 ms, T = 10 ms, reports, then keeps its
 * reservation by ending every job at once until told to stop.
 */
static atomic_int nine_done;
static atomic_int nine_stop;
static int nine_err[9];

static void *nine_holder(void *arg)
{
    int i = (int) (intptr_t) arg;

    if (set_runmask(1U) == -1) {
        nine_err[i] = -1;
        atomic_fetch_add(&nine_done, 1);
        return NULL;
    }
    nine_err[i] = edf_set(1 * MS, 10 * MS);
    atomic_fetch_add(&nine_done, 1);
    if (nine_err[i] != 0)
        return NULL;
    while (!atomic_load(&nine_stop))
        sched_yield();
    return NULL;
}

static const char *case_nine(void)
{
    pthread_t thr[9];
    const char *res = "OK";

    for (int i = 0; i < 9; i++) {
        if (pthread_create(&thr[i], NULL, nine_holder, (void *) (intptr_t) i))
            return "SETUP-FAIL";
        while (atomic_load(&nine_done) <= i)
            sched_yield();
    }
    atomic_store(&nine_stop, 1);
    for (int i = 0; i < 9; i++)
        pthread_join(thr[i], NULL);
    for (int i = 0; i < 8; i++)
        if (nine_err[i] != 0)
            res = "FIRST-EIGHT-REFUSED";
    if (res[0] == 'O')
        res = err_name(nine_err[8]);
    return res;
}

/* Set admission (__sched_edf_admit). Members are worker threads pinned to
 * hart 0 that block on a semaphore until the set is admitted, so the call
 * finds them parked and outside the class.
 */
#define SET_MAX 4
#define EQ_JOBS 2

struct set_member {
    pthread_t tid;
    sem_t go;
    int index;      /* 1-based task index in the set */
    long spin;      /* ns per job, 0: hold only */
    atomic_int ready;
};

static atomic_int set_stop;
static atomic_uint set_seq;
static char set_log[SET_MAX * EQ_JOBS][8]; /* "t1.1" per job start */

static void *set_worker(void *arg)
{
    struct set_member *m = arg;

    if (set_runmask(1U) == -1)
        return NULL;
    atomic_store(&m->ready, 1);
    while (sem_wait(&m->go) != 0)
        ;
    if (m->spin == 0)
        return NULL;
    /* The first yield waits for the set's first release (offset > 0): all
     * members are then released together and ranked by deadline and index.
     */
    sched_yield();
    for (int j = 1; j <= EQ_JOBS && !atomic_load(&set_stop); j++) {
        unsigned k = atomic_fetch_add(&set_seq, 1);

        if (k < SET_MAX * EQ_JOBS)
            snprintf(set_log[k], sizeof set_log[k], "t%d.%d", m->index, j);
        spin_ns((uint64_t) m->spin);
        sched_yield();
    }
    return NULL;
}

/* Start n members, admit them as one set of (c[i], t[i]) with offset off on
 * hart 0, release them, and join them. Returns the call's errno (0 on
 * success).
 */
static int run_set(int n, const long c[], const long t[], long spin, long off)
{
    struct set_member m[SET_MAX];
    struct sched_edf_entry e[SET_MAX];
    int err;

    memset(m, 0, sizeof m);
    memset(e, 0, sizeof e);
    atomic_store(&set_stop, 0);
    atomic_store(&set_seq, 0);
    memset(set_log, 0, sizeof set_log);
    for (int i = 0; i < n; i++) {
        m[i].index = i + 1;
        m[i].spin = spin;
        sem_init(&m[i].go, 0, 0);
        if (pthread_create(&m[i].tid, NULL, set_worker, &m[i]) != 0)
            return -1;
        while (!atomic_load(&m[i].ready))
            sched_yield();
        e[i].tid = m[i].tid;
        e[i].hart = 0;
        e[i].budget.tv_sec = c[i] / 1000000000L;
        e[i].budget.tv_nsec = c[i] % 1000000000L;
        e[i].period.tv_sec = t[i] / 1000000000L;
        e[i].period.tv_nsec = t[i] % 1000000000L;
        e[i].offset.tv_sec = off / 1000000000L;
        e[i].offset.tv_nsec = off % 1000000000L;
    }
    err = __sched_edf_admit(e, n) == -1 ? errno : 0;
    if (err)
        atomic_store(&set_stop, 1);
    for (int i = 0; i < n; i++)
        sem_post(&m[i].go);
    for (int i = 0; i < n; i++)
        pthread_join(m[i].tid, NULL);
    return err;
}

/* W4: (30, 50), (40, 70) ms, utilization 41/35: the set is refused. */
static const char *case_w4(void)
{
    static const long c[] = {30 * MS, 40 * MS}, t[] = {50 * MS, 70 * MS};

    return err_name(run_set(2, c, t, 0, 0));
}

/* equal: (2, 10), (2, 10) ms released together. Equal deadlines: the lower
 * task index runs first. Prints the job order, as the model's run events.
 */
static void equal_case(char *out, size_t len)
{
    static const long c[] = {2 * MS, 2 * MS}, t[] = {10 * MS, 10 * MS};
    int err = run_set(2, c, t, 2 * MS, 5 * MS);
    unsigned n = atomic_load(&set_seq);

    if (err) {
        snprintf(out, len, "%s", err_name(err));
        return;
    }
    out[0] = '\0';
    for (unsigned k = 0; k < n && k < SET_MAX * EQ_JOBS; k++) {
        size_t used = strlen(out);

        snprintf(out + used, len - used, "%s%s", k ? " " : "", set_log[k]);
    }
}

/* --release */
struct rel_task {
    const char *name;
    long period;   /* ns */
    uint64_t spin; /* ns of instructions per job */
    int err;
    unsigned jobs;
    uint64_t start[MAX_JOBS]; /* rdtime at the start of each job */
    uint64_t end[MAX_JOBS];
};

static uint64_t rel_stop_at; /* rdtime */

static void *rel_worker(void *arg)
{
    struct rel_task *k = arg;

    if (set_runmask(1U) == -1) {
        k->err = -1;
        return NULL;
    }
    k->err = edf_set((long) k->spin + 1 * MS, k->period);
    if (k->err != 0)
        return NULL;
    while (k->jobs < MAX_JOBS) {
        uint64_t now = edf_rdtime();

        if (now >= rel_stop_at)
            break;
        k->start[k->jobs] = now;
        spin_ns(k->spin);
        k->end[k->jobs] = edf_rdtime();
        k->jobs++;
        sched_yield();
    }
    return NULL;
}

/* Check one reservation: job j releases at start[0] + j * T. */
static int rel_check(const struct rel_task *k)
{
    uint64_t t_steps = (uint64_t) k->period * rate / 1000000000ULL;
    uint64_t worst = 0;
    unsigned misses = 0, early = 0;

    for (unsigned j = 0; j < k->jobs; j++) {
        uint64_t rel = k->start[0] + j * t_steps;
        uint64_t late;

        if (k->start[j] + 2 < rel) { /* 2 steps of slack for the base */
            early++;
            continue;
        }
        late = k->start[j] > rel ? steps_to_ns(k->start[j] - rel) : 0;
        if (late > worst)
            worst = late;
        if (k->end[j] > rel + t_steps)
            misses++;
    }
    printf(
        "edf-release: %s T=%ldms jobs=%u worst_start_late_ns=%lu early=%u "
        "missed=%u\n",
        k->name, k->period / MS, k->jobs, (unsigned long) worst, early, misses);
    return k->jobs >= 2 && early == 0 && misses == 0 &&
           worst <= EDF_RELEASE_TOL_NS;
}

static int run_release(void)
{
    static struct rel_task x = {.name = "X", .period = 10 * MS, .spin = 1 * MS};
    static struct rel_task y = {.name = "Y", .period = 4 * MS, .spin = MS / 2};
    pthread_t tx, ty;
    int ok;

    rel_stop_at = edf_rdtime() + RELEASE_RUN_NS * rate / 1000000000ULL;
    if (pthread_create(&tx, NULL, rel_worker, &x) ||
        pthread_create(&ty, NULL, rel_worker, &y)) {
        printf("edf-release: SETUP-FAIL\n");
        return 1;
    }
    pthread_join(tx, NULL);
    pthread_join(ty, NULL);
    if (x.err || y.err) {
        printf("edf-release: admit X=%s Y=%s\n", err_name(x.err),
               err_name(y.err));
        return 1;
    }
    ok = rel_check(&x);
    ok = rel_check(&y) && ok;

    /* The first jobs in time order, for reading the schedule by eye. */
    for (unsigned i = 0, a = 0, b = 0; i < 12 && (a < x.jobs || b < y.jobs);
         i++) {
        int take_x = b >= y.jobs || (a < x.jobs && x.start[a] < y.start[b]);
        const struct rel_task *k = take_x ? &x : &y;
        unsigned j = take_x ? a++ : b++;

        printf("edf-release: order %s%u start_us=%lu end_us=%lu\n", k->name,
               j + 1,
               (unsigned long) (steps_to_ns(k->start[j] - x.start[0]) / 1000),
               (unsigned long) (steps_to_ns(k->end[j] - x.start[0]) / 1000));
    }
    printf("edf-release: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *s;

    rate = cycles_per_sec();
    if (rate == 0) {
        printf("edf-admit: no timebase\n");
        return 1;
    }
    s = getenv("RTMUX_ICOUNT");
    if (s && *s)
        icount_shift = (unsigned) atoi(s);

    if (argc > 1 && strcmp(argv[1], "--release") == 0)
        return run_release();

    printf("edf-admit: q-gt-t %s\n", in_thread(case_q_gt_t, NULL));
    printf("edf-admit: two-harts %s\n", in_thread(case_two_harts, NULL));
    printf("edf-admit: set-get %s\n", in_thread(case_set_get, NULL));
    printf("edf-admit: reject-keeps %s\n", in_thread(case_reject_keeps, NULL));
    printf("edf-admit: nine %s\n", case_nine());
    printf("edf-admit: w4 %s\n", case_w4());
    {
        char order[64];

        equal_case(order, sizeof order);
        printf("edf-admit: equal %s\n", order);
    }
    return 0;
}
