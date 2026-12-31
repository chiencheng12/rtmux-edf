# Opt-in partitioned EDF: design

Status: draft. Numbers marked **[E]** come from Task E
(`docs/evidence/edf-qemu/calibration.tsv`, `calibration-harts.tsv` and the
`unit: count` blocks in `docs/rt-budgets.md`). Source references are to
RTMux `main` at `6485811` unless stated otherwise.

The class exists only under `CONFIG_SCHED_EDF=y`, a new Kconfig option that
defaults to `n` and is set by no file under `configs/`, for the QEMU-only
prototype in `docs/temporal-partitioning-feasibility.md`. With the option
off, every path below compiles out, `SCHED_EDF` is rejected with `EINVAL`,
and `make check-rt` and `make check-rt-budgets` pass unchanged.

## Model

A reservation is one thread with budget Q, period T and implicit deadline
D = T, pinned to one hart. It releases job k (k = 1, 2, ...) at
`base + offset + (k - 1) T`. A job may run for at most Q; it completes when
the thread calls `sched_yield()`, and the thread then waits for its next
release. Because D = T, a job's deadline is the release of the next job, so
one per-hart event time covers both. Late jobs are discarded by default. No
reclaim, no CBS, no IPC inside a job, no LKL.

## ABI

Public header: `include/sched.h` defines `SCHED_EDF` = 8, the parameter
accessors below, and the set-admission call. Two forms, each for what the
other cannot do:

1. Policy value `SCHED_EDF` = 8, for one pinned reservation and for
   `sched_getscheduler()` to report the class:
   - `ksched_ok()` (`misc.c:69`, the `policy > SCHED_SPORADIC` check)
     accepts 8 when the option is on.
   - `sched_set_noop_status()` (`kernel/sched/policy.c:46`) treats 8 like
     `SCHED_SPORADIC`: never a no-op, always re-validated.
   - The set path copies the whole `struct sched_param` for 8, as it does
     for `SCHED_SPORADIC` (`policy.c:254-276` copies only `sched_priority`
     for other policies).
   - The information path (`policy.c:410-420`) accepts 8.
2. A new kernel call, `sched_edf_admit()`, that admits a set: an array of
   {tid, budget, period, offset, hart or any}. It admits every entry or
   none, places `any` entries (Placement), and gives the whole set one
   release base, so that the first jobs of W1 to W8 release together as in
   the model. Policy value 8 alone cannot do this: a set admitted one
   thread at a time is neither all-or-nothing nor placed by decreasing
   utilization. The call is added to the kcall enum, dispatch table, libc
   stub and argument layout together.

   As built: slot 92 (`__KSYS_SCHED_EDF_ADMIT`, the former
   `__KSYS_SCHED_SPARE0`), libc `__sched_edf_admit(set, count)` with
   `struct sched_edf_entry` {tid, hart, budget, period, offset} from
   `include/sched.h`, at most `SCHED_EDF_SET_MAX` = 8 entries. It requires
   `RTMUX_PRIV_CAP_SCHED` (`EPERM`). Each thread belongs to the caller's
   process, holds no reservation yet and is already pinned to the hart its
   entry names (`EINVAL` otherwise); `SCHED_EDF_ANY` is `EINVAL` until Task K
   adds Placement. Errors as for policy 8 (`ENOSPC`, `EBUSY`), checked for
   the whole set before any thread changes. Task indices follow the entry
   order. A kernel built without `CONFIG_SCHED_EDF` returns `ENOSYS`.

Parameters reuse the existing `struct sched_param` union
(`include/sys/_pthreadtypes.h:27-39`); no existing structure changes:

| Field | Set | Get |
|-------|-----|-----|
| `ss_init_budget` | budget C (nominal; the kernel inflates it, Admission) | C as set |
| `ss_repl_period` | T (= D) | T as set |
| `ss_low_priority` | must be 0 | the hart |
| `ss_max_repl` | must be 0 | throttle count |
| `sched_priority` | ignored; the class sets dispatch priority | dispatch priority |

`include/sched.h` names them `SCHED_EDF_BUDGET(p)`, `SCHED_EDF_PERIOD(p)`,
`SCHED_EDF_HART(p)` and `SCHED_EDF_THROTTLES(p)`.

Throttle counter: the kernel counts the jobs of the reservation that
depleted (States). A program reads it with `sched_getparam()` on its own
thread, as `SCHED_EDF_THROTTLES(&param)`; `edf-workload` reads it at each
release (Task I, step 5).

With policy 8 the hart is the thread's runmask, which must name exactly one
hart. Calling it again on an admitted thread modifies C and T (the new
values are admitted against the hart without the old ones, and take effect
as States gives); setting any other policy removes the reservation.

ABI checks with policy value 8 on a scratch branch (Task F, step 3): on
`0a5956b`, with only `#define SCHED_EDF 8` in `include/sched.h`, 8 let
through the `policy > SCHED_SPORADIC` test of `misc.c:69`, and 8 added to
the early return of `kernel/sched/policy.c:46`, after `make defconfig`:

```
$ make check-syscall-abi
syscall-abi: 101 slots, 59 kcall_args structs, 64 pointer-width fields checked
$ make check-kcall-layouts
check-kcall-layouts: self-test ok
check-kcall-layouts: not in both images in this config: kcall_args_trace_args
check-kcall-layouts: ok (45 structs)
$ make check-libc-abi
check-libc-abi: self-test ok
check-libc-abi: ok (681 exports)
public prototypes: linked 437 external function references
check-sysconf-names: ok (128 names)
```

All three pass, so the policy value is the ABI and no dedicated kernel call
replaces it. The set-admission call of form 2 is an addition, for
Placement; adding it updates the kcall layouts in the same change, and the
three checks must still pass.

## Validation

Checked in this order; nothing is changed when a check fails.

| Check | Error |
|-------|-------|
| `CONFIG_SCHED_EDF=n` | `EINVAL` |
| caller lacks `RTMUX_PRIV_CAP_SCHED` (register, modify or remove, regardless of priority) | `EPERM` |
| not 0 < C <= T <= 2^40 ns, or the inflated Q > T | `EINVAL` |
| `ss_low_priority` or `ss_max_repl` nonzero | `EINVAL` |
| runmask or set entry names more than one hart | `EINVAL` |
| the hart is outside `LEGAL_CPU_BITMASK` | `EINVAL` |
| `base + offset + T` would overflow 64 bits | `EINVAL` |
| kernel started without `rtmux.icount=` (costs cannot be converted, Admission) | `EINVAL` |
| hart already holds `CONFIG_SCHED_EDF_MAX` (8) reservations | `ENOSPC` |
| admission fails on the hart, or no placement exists for the set | `EBUSY` |
| no memory for the reservation | `EAGAIN` |

The existing priority check (`misc.c:66-68`) is unchanged; the capability
check above is in addition to it. `ENOSPC` keeps the
`CONFIG_SCHED_EDF_MAX` limit apart from an admission failure, so the ninth
reservation of `edf-admit` (8 at 0.1 already admitted, 0.9 total) shows
which rule rejected it.

The more-than-one-hart check comes before the hart-validity check. At
`CPUS=1`, where `check-edf` runs `edf-admit` (Task H), hart 1 is already
outside `LEGAL_CPU_BITMASK`, so with the opposite order a runmask naming
harts 0 and 1 would be rejected by the validity rule and the two-hart rule
would never be exercised.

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
| runnable | job pending, budget left, on its hart's ready structure |
| running | runnable and current on its hart |
| depleted | job used Q; throttled, off the ready structure until the next release |
| missed | deadline reached with the job unfinished and not depleted; job discarded |
| removed | reservation gone, utilization returned to the hart |

- Late jobs are discarded by default.
- At equal times, events are processed in the order completion, deadline,
  exhaustion, release. A job whose execution ends at t therefore meets a
  deadline at t.
- A depleted job is throttled (Definitions, Notation): its unfinished
  remainder is discarded, it ends with a terminal `throttle` event and is
  not counted as a miss, and the next job is released at the next period.
  `miss` is only for a job that reaches its deadline unfinished without a
  throttle. The model follows the same rule.
- Ties between jobs: lower task index, then earlier release (the model's
  rule). The task index is the entry's position in its admitted set.
- Sporadic depletion only lowers the base priority, so a PI boost, ceiling
  or loan keeps the thread running (`dispatch.c:878-883`). Depletion here
  takes the thread off the ready structure, so nothing keeps it running.

Modification (policy 8 again on an admitted thread):

- The new C and T are admitted at once, against the hart without the old
  values. If admission fails, nothing changes (`EBUSY`).
- They take effect at the next release, not at once. The current job keeps
  its Q and its deadline; the next job is released at that deadline (the
  old T) and uses the new Q and T, and later releases follow the new T.
- In the registered state there is no current job, so the first release
  keeps its time and uses the new values.
- Because the Q of every reservation on a hart depends on the others
  (Admission, P_i), admitting, modifying or removing one reservation
  recomputes the Q of the others on that hart; each takes its new Q at
  its own next release, by the same rule.

Removal (another policy, exit, or an error):

- The reservation leaves its state at once. Its current job, if any, is
  dropped with no further `complete`, `miss` or `throttle` event.
- It cancels the reservation's pending budget expiry, its pending release
  (its entry in the hart's `CLOCK_OWNER_EDF` candidate) and its pending-
  expiry flag (Enforcement), so no event of the reservation follows the
  removal.
- Its utilization is returned to the hart at once.

Runtime changes at an event time: a modification or removal requested at
time t is applied after the events at t (States, equal times). A release
at t therefore uses the old values, and a removal at t does not suppress a
completion at t. `edf-model.py --actions` applies its lines by the same
rule.

## Precedence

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

Thread lifecycle:

- fork: the child is not admitted; it starts `SCHED_FIFO` at the parent's
  base priority.
- exec: the reservation stays with the thread.
- exit, or a policy other than `SCHED_EDF`: the reservation is removed, a
  pending expiry or release is cancelled, and its utilization is returned.

## Enforcement

- Billing: an EDF block in `sched_account_switch()` (`dispatch.c:651`),
  beside the sporadic block (`dispatch.c:681-707`), charges the running
  job's stretch (`end - stamp`) at ns resolution.
- Budget expiry: when a job starts running, its expiry is
  `now + remaining`. In the running-hart path of
  `arch_timer_program_next()` (`cpu-misc.c:1248`, running path at
  1284-1321), after the boot-hart block (after line 1313), every hart trims
  `delta_ns` to the earlier of its budget expiry and its next EDF release.
  Today only the boot hart trims (to the timer wheel); the others tick
  every `nsec_inc`. The timer is still set through SBI `set_timer`, so
  `PB-TIMER-SBI-SET` is unchanged.
- Releases: `CLOCK_OWNER_EDF` is added after `CLOCK_OWNER_STALL`
  (`kernel/include/decls.h:149-157`) as a `clock_next_deadline()`
  candidate, the hart's next release, so that a tickless idle hart wakes
  for it. The diagnostic bounds at `clock-core.c:390-391,400` move to the
  new last tag.
- Tick check: beside the sporadic check in `clock_handler()`
  (`clock-core.c:264-280`), a backstop for an expiry the trimmed interrupt
  missed.
- Kernel-call bailout: `clock_handler()` returns early when the hart is in
  a kernel call (`clock-core.c:151`). The existing catch-up after a
  deferred timer, `clock_catch_up_due()`, covers only the boot hart
  (`kernel/include/decls.h:385-390`, `arch/riscv/exit.c:301-309`). So each
  hart gets a pending-expiry flag: the handler sets it when it bails out
  with this hart's budget expiry or release due, and the kernel exit path
  (`arch/riscv/exit.c`, beside the catch-up block) services it before
  returning to user mode: it depletes and throttles the running job, or
  raises the release. This is done on every hart. Removing or replacing a
  reservation clears its pending expiry. The delay is at most the longest
  kernel call (`c_kmax`); `edf-enforce` measures it with a large
  `msg_readiov` (Task G). **[E]**
- Depletion (Task G): the depleted thread waits in `STATE_WAITPAGE`, which
  nothing else in the kernel enters. It is entered outside any kernel call
  and `force_ready()` leaves it, so no signal, cancel or timeout ends the
  wait and writes a kernel call's error into the registers of a thread
  stopped in user mode. Only the release, or the removal of the
  reservation (through its own hart), readies it; a kill or a stop takes
  effect then.
- Trace: under `CONFIG_INSTRUMENTATION`, one event per release, deplete and
  throttle, with the reservation and job index in its data words.

## Admission

Per hart h, over the reservations i placed on it:

```
sum_i  Q_i / T_i  <=  1
Q_i = C_i + (ceil(C_i / 1 ms) * c_tick + (1 + P_i) * (c_cs + c_settimer)
             + 2 * c_sys + x_i * c_ipi) * 2^s * r_1 / r_m      [ns]
P_i = sum, over the other reservations j on hart h, of ceil(T_i / T_j)
```

- C_i, T_i: the values the caller passes (ns). 1 ms is one tick at
  `CONFIG_TIMER_HZ=1000`.
- P_i bounds the releases of the other reservations, and so the
  preemptions, inside one job of i; the kernel bills each of them to the
  running job. It depends on which reservations share the hart, so Q_i is
  computed for a candidate set on a hart, and changes when that set
  changes (States, Modification).
- Without the `x_i * c_ipi` term the formula is C'_i of Definitions,
  Notation, and Q_i = C'_i. Every cost appears in it once; admission adds
  nothing else, so no cost is counted twice.
- x_i = 1 for a reservation whose release is raised from another hart,
  else 0. Releases are raised by the per-hart release timer of the
  reservation's own hart (Multiple harts), so no job release crosses
  harts and x_i = 0 for every reservation; the term stays in the formula
  for a design that raises releases from one hart. Counting it anyway
  would cost much: the 2026-12-21 trial at `E(1, 2)` measured a `c_ipi`
  maximum of about 126,000 instructions, about 0.5 ms per job, enough to
  refuse W5 on hart 0.
- The kernel's cost table (`kernel/sched/edf-costs.h`) therefore has no
  `c_ipi` column.
- Costs: instruction counts from the `plain` rows of `calibration.tsv` at
  shift s (Task E, step 7). The kernel uses the per-event maximum, the
  largest `max_instructions` over the 5 runs, so a job whose overhead is
  above the median still fits in Q_i. `c_tick` has no per-event sample
  (`max_instructions` is `NA`), so it uses the largest per-run
  `instructions`. `c_ipi` has rows for shift 1 only, so its value at
  another shift is the shift-1 count. Run 2 of Task I uses the medians
  instead (Definitions, Notation).
- Conversion: `count * 2^s` ns, s being the `rtmux.icount=` value that
  `emu.sh` appends to the kernel command line (Starting point, Time and
  instruction counting). r_m is the median per-hart `instr_per_vsec` at m
  harts in `calibration-harts.tsv`, m the number of harts in
  `LEGAL_CPU_BITMASK`; r_1 / r_1 = 1.
- The costs, per shift, and r_1 / r_m, per hart count, are compiled into
  a table in the kernel after Task E. A shift or hart count with no row is
  rejected with `EINVAL`.
- Rounding: Q_i is rounded up to a `rdtime` step (100 ns). Each Q_i / T_i
  is held in fixed point with 20 fractional bits, rounded up, so the sum
  never under-states the exact one.
- The budget the kernel enforces is this Q_i (Definitions: Q = C').
- Nominal form, used by `edf-model.py` and its Run 1: Q_i = C_i, the sum
  compared exactly with integer arithmetic.
- The test is valid only for partitioned scheduling with implicit
  deadlines.

| Input | Run | Task E artifact |
|-------|-----|-----------------|
| `c_tick` | `edf-calib` | `calibration.tsv`, `cost` = `c_tick`, `kernel` = `plain` |
| `c_cs` | `edf-calib` | `calibration.tsv`, `cost` = `c_cs`, `kernel` = `plain`, from the `edf-spin` yield ping-pong |
| `c_settimer` | `edf-calib` | `calibration.tsv`, `cost` = `c_settimer`, `kernel` = `plain`, from the 1,000 bracketed `timer_settime` re-arms |
| `c_sys` | `edf-calib` | `calibration.tsv`, `cost` = `c_sys`, `kernel` = `plain`, from the 1,000 bracketed calls (the call named in `docs/evidence/edf-qemu.md`) |
| `c_kmax` | `edf-calib-instr` | `calibration.tsv`, `cost` = `c_kmax`, `kernel` = `instr`; not in Q_i, it bounds the enforcement delay |
| `c_ipi` | `edf-calib` at `E(1, 2)` | `calibration.tsv`, `cost` = `c_ipi`, `kernel` = `plain` |
| r_m | `edf-calib-harts` | `calibration-harts.tsv` |

`scripts/edf-design-check.sh` checks that every cost name above appears
both here and as a `cost` in `calibration.tsv`.

## Placement

- An entry names its hart, or `any`.
- `any` entries are placed by first-fit decreasing utilization: sorted by
  decreasing exact utilization C_i / T_i (compared by cross-multiplication
  in 128 bits, not in fixed point), equal utilizations in input order, and
  each tried on harts 0, 1, ... in ascending index; it goes to the first
  hart whose admission test (above), with every Q recomputed for the
  hart's set plus the entry, still holds.
- The sort uses the nominal C_i, because Q_i is known only once the hart's
  set is (Admission, P_i). `edf-model.py` sorts the same way, so the kernel
  and the model place a set identically; the model then tests each hart
  with the nominal Q_i = C_i.
- A set is admitted all at once or not at all: if any entry cannot be
  placed or admitted, nothing changes and the call returns `EBUSY`.
- W6 (the four tasks of W1 and W2, unpinned, 2 harts) sorts as
  (40,70), (30,60), (40,90), (20,50) and lands exactly as W5: W1 on hart 0,
  W2 on hart 1.

## Multiple harts

- Every hart arms its own budget expiry and release interrupt, not only
  the boot hart (`clock-core.c:110,128`).
- Idle stealing and every migration path skip EDF reservations: the kick
  in `dispatch.c:176-207`, `idle_pick_thread()` (`kernel/core/idle.c:131-155`)
  and the steal scan of `select_thread_default()` (`dispatch.c:336-456`).
  Pinning also uses the runmask, kept inverted (a set bit means the thread
  may not run there), but each path skips EDF reservations explicitly, so
  pinning does not rest on the mask alone. `set_runmask()` on an EDF
  thread returns `EINVAL`.
- Release timers fire on the reservation's own hart. A wake that crosses
  harts (the first release of a set admitted from another hart, a
  removal) sends `IPI_RESCHED` with `SENDIPI(cpu, IPI_RESCHED)`
  (`kernel/include/smpswitch.h:102`).
- A reservation that names a hart outside `LEGAL_CPU_BITMASK` (an index at
  or above `CPUS`, or a hart dropped at boot) is rejected with `EINVAL`
  (`kernel/include/smpswitch.h:55-63`).

## Interference at CPUS=1

Roottask, console server, `dev-nvme` interrupt service thread (IST), tick,
stall detector. Workloads print only after their window and do no disk I/O
inside it, checked with `-trace pci_nvme_io_cmd` in the Task I runs.
