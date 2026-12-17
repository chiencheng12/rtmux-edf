# Opt-in partitioned EDF: design

Status: draft. Numbers marked **[E]** come from Task E
(`docs/evidence/edf-qemu/calibration.tsv` and the `unit: count` blocks in
`docs/rt-budgets.md`).

The class exists only under `CONFIG_SCHED_EDF=y`, a new Kconfig option that
defaults to `n` and is set by no file under `configs/`, for the QEMU-only
prototype in `docs/temporal-partitioning-feasibility.md`. With the option
off, every path below compiles out, `SCHED_EDF` is rejected with `EINVAL`,
and `make check-rt` and `make check-rt-budgets` pass unchanged.

## Model

A reservation is one thread with budget Q, period T and implicit deadline
D = T, pinned to one hart. It releases a job at `base + offset + k T`
(k = 0, 1, ...). A job may run for at most Q; it completes when the thread
calls `sched_yield()`, and the thread then waits for its next release.
Because D = T, a job's deadline is the release of the next job, so one
per-hart event time covers both. Late jobs are discarded by default. No
reclaim, no CBS, no IPC inside a job, no LKL.

## ABI

Both forms the spec allows, each for what the other cannot do:

1. Policy value `SCHED_EDF` = 8 in `<sched.h>`, for one pinned reservation
   and for `sched_getscheduler()` to report the class:
   - `ksched_ok()` (`kernel/core/misc.c`, the `policy > SCHED_SPORADIC`
     check) accepts 8 when the option is on.
   - `sched_set_noop_status()` (`kernel/sched/policy.c:46`) treats 8 like
     `SCHED_SPORADIC`: never a no-op, always re-validated.
   - `ksys_sched_set()` copies the whole `struct sched_param` for 8, as it
     does for `SCHED_SPORADIC`; the default case copies only
     `sched_priority`.
   - `ksys_sched_get()` returns Q and T; `ksys_sched_info()` accepts 8.
2. A new kernel call that admits a set: an array of {tid, Q, T, offset,
   hart or any}. It admits every entry or none, places `any` entries by
   first-fit decreasing, and gives the whole set one release base, so that
   the first jobs of W1 to W8 release together as in the model. Added to
   the kcall enum, dispatch table, libc stub and argument layout together,
   so `check-syscall-abi` and `check-kcall-layouts` keep passing.

Parameters reuse the existing `struct sched_param` union
(`include/sys/_pthreadtypes.h`); no structure changes, so `check-libc-abi`
keeps passing:

| Field | Meaning |
|-------|---------|
| `ss_init_budget` | Q |
| `ss_repl_period` | T (= D) |
| `ss_low_priority`, `ss_max_repl` | must be 0 |
| `sched_priority` | ignored; the class sets dispatch priority |

With policy 8 the hart is the thread's runmask, which must name exactly
one hart. Calling it again on an admitted thread modifies Q and T (the new
values are admitted against the hart without the old ones, and take effect
at the next release); setting any other policy removes the reservation.

## Validation

Checked in this order; nothing is changed when a check fails.

| Check | Error |
|-------|-------|
| `CONFIG_SCHED_EDF=n` | `EINVAL` |
| caller lacks `RTMUX_PRIV_CAP_SCHED` | `EPERM` |
| not 0 < Q <= T <= 2^40 ns | `EINVAL` |
| `ss_low_priority` or `ss_max_repl` nonzero | `EINVAL` |
| runmask names more than one hart, or a hart not online | `EINVAL` |
| `base + offset + T` would overflow 64 bits | `EINVAL` |
| hart already holds `CONFIG_SCHED_EDF_MAX` (8) reservations | `EBUSY` |
| admission fails on the hart, or no placement exists for the set | `EBUSY` |
| no memory for the reservation | `EAGAIN` |

The overflow check runs before any absolute release or deadline is stored.
With T <= 2^40 ns each step adds at most about 18 minutes, and a
reservation reaches the end of the 64-bit ns range only after about 584
years of virtual time.

## States

```
registered -> waiting -> runnable <-> running -> waiting   (sched_yield)
                 ^           |            |
                 |           +--> missed -+                (deadline, unfinished)
                 |                        |
                 +------- depleted <------+                (budget used up)
any state -> removed                       (other policy, exit, error)
```

| State | Meaning |
|-------|---------|
| registered | admitted, first release not reached |
| waiting | no pending job; blocked until the next release |
| runnable | job pending, budget left, on its hart's run queue |
| running | runnable and current on its hart |
| depleted | job used Q; off every run queue until the next release (hard throttle) |
| missed | deadline reached with the job unfinished and not depleted; job discarded |
| removed | reservation gone, utilization returned to the hart |

- A depleted job reaching its deadline is discarded without a miss event:
  it was already reported as a throttle. (The model follows the same rule.)
- At equal times, events are processed in the order deadline, then
  exhaustion, then release, then completion. A job whose execution ends at
  t meets a deadline at t: the spec's model counts (10 fixed-priority
  misses for (2,5),(4,7), of which 10 other jobs end exactly at their
  deadline) hold only under that reading.
- Ties between jobs: lower admission index, then earlier release (the
  model's rule).
- Sporadic depletion only lowers the base priority, so a loan keeps the
  thread running (`dispatch.c:878-881`). Depletion here takes the thread off
  the run queue, so no loan keeps it running.

## Precedence and dispatch

The dispatcher is a 256-level priority bitmap with per-hart queues
(`kernel/sched/dispatch.c`). EDF runs inside it through a band of
`CONFIG_SCHED_EDF_MAX` = 8 levels, 64 to 71:

- Each hart keeps a sorted array of at most 8 entries (its ready
  structure), ordered by absolute deadline with the tie rule above.
- The runnable entry of rank r (0 = earliest deadline) gets dispatch
  priority 71 - r. A release, completion, miss or depletion re-ranks that
  hart's entries; picking, preemption and `IPI_RESCHED` reuse the existing
  paths.
- 64 is just above `RTMUX_PRIO_USER_MAX_DEFAULT` (63,
  `internal/include/sys/priority-bands.h`), in the privileged range that
  `RTMUX_PRIV_CAP_SCHED` already gates. So every user FIFO priority,
  including the rate-monotonic 60 and 59 of Task I, the servers (10), device
  ISTs (21) and the IRQ demux (22), runs only when no EDF job is runnable on
  that hart. A thread above 71 preempts EDF jobs and counts as
  interference.

## Accounting and enforcement

- Billing: an EDF block in `sched_account_switch()` (`dispatch.c:651`),
  beside the sporadic block (`dispatch.c:680-704`), charges the running
  job's stretch at ns resolution.
- Budget expiry: when a job starts, its expiry is `now + remaining`. The
  running-hart path of `arch_timer_program_next()` (`cpu-misc.c:1283`)
  trims the next interrupt to the earlier of the expiry and the hart's next
  release, on every hart. Today only the boot hart trims (to the timer
  wheel); the others tick every `nsec_inc`. The timer is still set through
  SBI `set_timer`, so `PB-TIMER-SBI-SET` is unchanged.
- Releases: `clock_next_deadline()` (`clock-core.c:480`) gets a
  `CLOCK_OWNER_EDF` candidate, the hart's next release, for every hart, so
  a tickless idle hart wakes for it.
- Tick check: beside the sporadic check in `clock_handler()`
  (`clock-core.c:270-279`), a backstop for an expiry the trimmed interrupt
  missed.
- Kernel-call bailout: `clock_handler()` returns early when the hart is in
  a kernel call (`clock-core.c:151`), so an expiry inside a call is
  enforced at the call's exit. This is an enforcement delay of up to the
  longest kernel call; `edf-enforce` measures it with
  `ipc-roundtrip readiov-large`. **[E]**

## Admission

Per hart h, over its reservations i, with each Q inflated by Task E costs:

```
sum_i  Q'_i / T_i  <=  1
Q'_i = Q_i + ceil(Q_i / P) c_tick + c_cs + c_settimer + 2 c_sys + x_i c_ipi
```

where P is the tick period (1 ms at `CONFIG_TIMER_HZ=1000`) and x_i = 1 for
a reservation on a run with more than one hart (its release or first
admission can come from another hart), else 0. Costs are measured in
instructions and converted to ns as `count x 2^shift`, the shift being the
`rtmux.icount=` value `emu.sh` passes on the kernel command line. The test
is valid only for partitioned scheduling with implicit deadlines.

| Input | Task E artifact |
|-------|-----------------|
| c_tick | `calibration.tsv` row c_tick, from `edf-calib` |
| c_cs | `calibration.tsv` row c_cs, half an empty `ipc-roundtrip` minus send and reply |
| c_settimer | `tracelogger-kcall` block for the timer and sleep calls |
| c_sys | `tracelogger-kcall` block |
| c_ipi | `calibration.tsv` row c_ipi, at `E(1, 2)` |

The per-job term mirrors the Task E headroom rule (12 jobs per W1
hyperperiod, each `c_cs + c_settimer + 2 c_sys`). **[E: values]**

Placement: a named hart, or first-fit decreasing utilization (by Q'/T)
over the online harts, ties by admission index, as `scripts/edf-model.py`.
A set is admitted all at once or not at all.

## Multiple harts

- Every hart arms its own budget expiry and release interrupt, not only
  the boot hart (`clock-core.c:110,128`).
- Pinning uses the runmask, which is kept inverted (a set bit means the
  thread may not run there). Every path that moves a thread is checked:
  `kick_idle_hart()`, `select_cpu()` and `switched_away()`
  (`dispatch.c:176-250`), the steal phase of `select_thread_default()`, and
  all three phases of `idle_pick_thread()` (`kernel/core/idle.c`). They
  already honor the runmask; each also skips EDF reservations explicitly,
  so pinning does not rest on the mask alone. `set_runmask()` on an EDF
  thread returns `EINVAL`.
- A release is raised on the reservation's own hart. A wake that crosses
  harts (the first release of a set admitted from another hart, a removal)
  goes through `smp_resched()`.
- Offline: taking a hart offline is rejected with `EBUSY` while a
  reservation is pinned to it. RTMux at `6485811` has no runtime
  hart-offline path; a hart leaves the online mask only in
  `smp_drop_cpu()` (`kernel/ext/smp.c`), at boot, for a hart that never
  started. So the class adds an offline request, a kernel call
  `hart_offline(hart)` gated by `RTMUX_PRIV_CAP_SCHED`, which checks in
  order:

  | Check | Error |
  |-------|-------|
  | hart out of range or not online | `EINVAL` |
  | hart is the boot hart | `EBUSY` |
  | a reservation is pinned to the hart | `EBUSY` |
  | otherwise (offlining itself is outside this project) | `ENOTSUP` |

  The reservation check runs under the same lock as admission, so a
  reservation cannot be admitted to a hart between the check and the
  answer. `edf-smp` calls it with a reservation on the hart and expects
  `EBUSY`, then removes the reservation and expects `ENOTSUP`. Admission
  also rejects a hart that is not online (`EINVAL`).

## Thread lifecycle

- fork: the child is not admitted; it starts `SCHED_FIFO` at the parent's
  base priority.
- exec: the reservation stays with the thread.
- exit, or a policy other than `SCHED_EDF`: the reservation is removed, a
  pending expiry or release is cancelled, and its utilization is returned.

## Known risk: W1 under fixed priority

In the zero-cost model, W1 under rate-monotonic priority misses 10 jobs of
task 2, and 10 other jobs of task 2 end exactly at their deadline. With
any per-job cost of 10 us or more, the model run on inflated C gives 30
misses, because those 10 jobs become late and, being discarded, push later
jobs late too. W2 stays at 10, and EDF misses none in either set even at
500 us per job. Task I requires exactly 10 and says a failure is reported
as such without changing the workloads, so the W1 fixed-priority count is
reported as measured, next to the model's count at the measured costs.

## Interference at CPUS=1

**[Pete]** roottask, console server, `dev-nvme` IST, tick, stall detector.
Workloads print only after their window and do no disk I/O inside it,
checked with `-trace pci_nvme_io_cmd`.
