#!/usr/bin/env python3
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
"""Host reference model of fixed-priority and partitioned EDF scheduling.

Usage:
    scripts/edf-model.py [--late discard|continue] [--hyperperiods N]
                         [--harts M] [--actions ACTIONS.tsv] FILE.tsv

The model is a unit-step simulation in integer time. It is the reference
that the kernel's job events are compared with (Task I), and the source of
the admission results in tests/userland/rt-latency/edf-admit.expect
(Task H). Its rules follow docs/edf-design.md (States, Admission,
Placement).

Not modeled: hardware time, interrupt and kernel overhead (ticks, timer
programming, context switches, kernel calls, IPIs) and self-suspension. A
job only runs or waits; the nominal budget is Q = C.

Input: a tab-separated file with a header row, one task per line. Lines
whose first character is '#' are comments. The columns, in this order:

    name  C  T  D  offset  policy  priority  overrun factor  overrun every  hart

- policy is `fp` or `edf`, the same for every task.
- priority is used by `fp`: the larger value runs first.
- overrun factor p/q multiplies C for an overrunning job; C*p/q must be an
  integer. Job j (counted from 1) overruns when j mod k = 0, where k is
  overrun every; k = 0 means never.
- hart is a hart index or `any` (`any` only under `edf`).

Three optional columns may follow, all together, for Run 2 of Task I:

    base_ns  release_charge_ns  overrun_ns

With them, time is in `rdtime` steps (100 ns), C is only the budget, and a
job's demand comes from these columns instead: base_ns, plus
release_charge_ns for each release of another task on the same hart that
finds the job running (it ran up to that instant and is not complete; a
release that ties with its completion, or arrives while it is preempted,
does not count), plus overrun_ns when overrun every selects the job. The
demand is rounded up to steps once per job. The overrun factor must stay
1/1. A modify action then changes only the budget and T. Without these
columns the demand is C (or C*p/q) and the budget is C.

Time steps: the unit [t-1, t) is deducted from the running job before the
events at t. At one t on one hart the events are printed in this order:
complete, miss (deadline), deplete and throttle (exhaustion), release, then
the dispatch decision (preempt, run). Within one kind, the lower task index
comes first, then the earlier release. A job whose demand reaches 0 at t
completes at t and does not miss a deadline at t.

Under `edf` a job's budget is C. A job whose budget reaches 0 with demand
left depletes: `deplete` and `throttle` are printed, its remainder is
discarded, and it is not a miss. Under `fp` there is no budget: an
overrunning job runs its whole demand. A job still unfinished at its
deadline prints `miss`; `--late discard` (the default) drops it, and
`--late continue` keeps it running with its old deadline.

Under `edf` the tasks are placed and admitted first. Pinned tasks stay on
their hart. `any` tasks are placed by first-fit decreasing utilization:
sorted by decreasing C/T (equal values in input order), each tried on harts
0, 1, ... in ascending order, and put on the first hart where the sum of
C/T stays at most 1. Every hart's sum is compared exactly. If the set fits,
one `admit hart=<h> task=<name>` line per task is printed in input order;
otherwise the single line `reject reason=EBUSY` is printed with no events.
Both are valid outcomes and exit 0.

Each hart releases jobs for N hyperperiods of its own set (the least common
multiple of its periods), counted from time 0, then stops releasing. The
harts are independent; the output is ordered by time, then hart.

--actions applies runtime changes from a tab-separated file with a header
row and the columns `time task operation Q T hart`:
- An action at time t is applied after every event at t.
- `modify` sets the task's C (demand and budget) and T, with D = T. The
  current job keeps its budget and deadline; the next release keeps its
  time and uses the new values, and later releases follow the new T.
  Under `edf` the new values must pass admission on the hart without the
  old ones.
- `remove` drops the task's current job with no further event and cancels
  its releases; no event of the task follows. Q and T may be `-`.
- hart must be the task's hart. Releases still stop at the hyperperiod
  limit of the original set.

Output: one line per event,
    t=<int> hart=<h> ev=<release|run|preempt|complete|miss|deplete|throttle> task=<name> job=<k>
with jobs numbered from 1 per task.

Exit status: 0 for any valid input, including a rejected set; 2 for an
invalid input or argument, with a message on standard error.
"""

import argparse
import math
import sys
from fractions import Fraction

COLUMNS = [
    "name",
    "C",
    "T",
    "D",
    "offset",
    "policy",
    "priority",
    "overrun factor",
    "overrun every",
    "hart",
]
RUN2_COLUMNS = COLUMNS + ["base_ns", "release_charge_ns", "overrun_ns"]
ACTION_COLUMNS = ["time", "task", "operation", "Q", "T", "hart"]
STEP_NS = 100  # one rdtime step

# Event kinds in their order at one time step on one hart.
COMPLETE, MISS, DEPLETE, THROTTLE, RELEASE, PREEMPT, RUN = range(7)
EV_NAME = {
    COMPLETE: "complete",
    MISS: "miss",
    DEPLETE: "deplete",
    THROTTLE: "throttle",
    RELEASE: "release",
    PREEMPT: "preempt",
    RUN: "run",
}


class InputError(Exception):
    """An input file or argument the model does not accept."""


def parse_int(text, what, lineno, minimum=None):
    try:
        value = int(text, 10)
    except ValueError:
        raise InputError(f"line {lineno}: {what} '{text}' is not an integer")
    if minimum is not None and value < minimum:
        raise InputError(f"line {lineno}: {what} {value} is below {minimum}")
    return value


def read_rows(path, *headers):
    """Return (header, rows) of a tab-separated file; rows are (lineno, fields).

    The header row must be one of `headers`."""
    try:
        with open(path, encoding="ascii") as f:
            lines = f.read().split("\n")
    except (OSError, UnicodeDecodeError) as e:
        raise InputError(f"{path}: {e}")
    if lines and lines[-1] == "":
        lines.pop()
    header = None
    rows = []
    for lineno, line in enumerate(lines, 1):
        if line.startswith("#"):
            continue
        fields = line.split("\t")
        if header is None:
            header = fields
            if header not in headers:
                raise InputError(
                    f"{path}: line {lineno}: header must be the columns "
                    + ", ".join(headers[0])
                    + " separated by tabs"
                    + (", optionally followed by " + ", ".join(headers[1][len(headers[0]):])
                       if len(headers) > 1 else "")
                )
            continue
        if len(fields) != len(header):
            raise InputError(
                f"{path}: line {lineno}: {len(fields)} fields, expected {len(header)}"
            )
        rows.append((lineno, fields))
    if header is None:
        raise InputError(f"{path}: no header row")
    return header, rows


class Task:
    def __init__(self, index, lineno, fields):
        name, c, t, d, offset, policy, prio, factor, every, hart = fields[:10]
        if not name or any(ch.isspace() for ch in name):
            raise InputError(f"line {lineno}: task name '{name}' is empty or has spaces")
        self.index = index
        self.name = name
        self.C = parse_int(c, "C", lineno, 1)
        self.T = parse_int(t, "T", lineno, 1)
        self.D = parse_int(d, "D", lineno, 1)
        if self.D > self.T:
            raise InputError(f"line {lineno}: D {self.D} is above T {self.T}")
        if self.C > self.D:
            raise InputError(f"line {lineno}: C {self.C} is above D {self.D}")
        self.offset = parse_int(offset, "offset", lineno, 0)
        if policy not in ("fp", "edf"):
            raise InputError(f"line {lineno}: policy '{policy}' is not fp or edf")
        self.policy = policy
        self.priority = parse_int(prio, "priority", lineno)
        p, slash, q = factor.partition("/")
        if not slash:
            raise InputError(f"line {lineno}: overrun factor '{factor}' is not p/q")
        p = parse_int(p, "overrun factor numerator", lineno, 1)
        q = parse_int(q, "overrun factor denominator", lineno, 1)
        if (self.C * p) % q:
            raise InputError(f"line {lineno}: C*p/q = {self.C}*{p}/{q} is not an integer")
        self.over_p, self.over_q = p, q
        self.every = parse_int(every, "overrun every", lineno, 0)
        if hart == "any":
            self.hart = None
        else:
            self.hart = parse_int(hart, "hart", lineno, 0)
        # Run 2 demand in ns (None without the optional columns).
        self.base_ns = self.charge_ns = self.over_ns = None
        if len(fields) > 10:
            base, charge, over = fields[10:]
            if (p, q) != (1, 1):
                raise InputError(f"line {lineno}: overrun factor must be 1/1 with base_ns")
            self.base_ns = parse_int(base, "base_ns", lineno, 1)
            self.charge_ns = parse_int(charge, "release_charge_ns", lineno, 0)
            self.over_ns = parse_int(over, "overrun_ns", lineno, 0)

    def overruns(self, job):
        return self.every != 0 and job % self.every == 0

    def demand(self, job, c):
        """Execution job number `job` wants: c, or c*p/q when it overruns."""
        if self.overruns(job):
            return c * self.over_p // self.over_q
        return c


def read_tasks(path):
    _, rows = read_rows(path, COLUMNS, RUN2_COLUMNS)
    tasks = [Task(i, lineno, fields) for i, (lineno, fields) in enumerate(rows)]
    if not tasks:
        raise InputError(f"{path}: no tasks")
    names = [t.name for t in tasks]
    if len(set(names)) != len(names):
        raise InputError(f"{path}: task names are not unique")
    if len({t.policy for t in tasks}) != 1:
        raise InputError(f"{path}: every task must have the same policy")
    return tasks


class Action:
    def __init__(self, order, lineno, fields, by_name):
        time, task, op, q, t, hart = fields
        self.order = order
        self.time = parse_int(time, "time", lineno, 0)
        if task not in by_name:
            raise InputError(f"actions line {lineno}: no task named '{task}'")
        self.task = by_name[task]
        if op not in ("modify", "remove"):
            raise InputError(f"actions line {lineno}: operation '{op}' is not modify or remove")
        self.op = op
        if op == "modify":
            self.Q = parse_int(q, "Q", lineno, 1)
            self.T = parse_int(t, "T", lineno, 1)
            if self.Q > self.T:
                raise InputError(f"actions line {lineno}: Q {self.Q} is above T {self.T}")
        else:
            for value, what in ((q, "Q"), (t, "T")):
                if value != "-":
                    parse_int(value, what, lineno, 1)
            self.Q = self.T = None
        self.hart = parse_int(hart, "hart", lineno, 0)
        self.lineno = lineno


def read_actions(path, tasks):
    by_name = {t.name: t for t in tasks}
    _, rows = read_rows(path, ACTION_COLUMNS)
    actions = [Action(i, lineno, fields, by_name) for i, (lineno, fields) in enumerate(rows)]
    actions.sort(key=lambda a: (a.time, a.order))
    return actions


def place(tasks, harts):
    """Return {task index: hart} for an admitted set, or None (EBUSY)."""
    for t in tasks:
        if t.hart is not None and t.hart >= harts:
            raise InputError(f"task {t.name}: hart {t.hart} is not below --harts {harts}")
    if tasks[0].policy == "fp":
        if any(t.hart is None for t in tasks):
            raise InputError("hart 'any' is only valid under edf")
        return {t.index: t.hart for t in tasks}
    load = [Fraction(0)] * harts
    where = {}
    for t in tasks:
        if t.hart is not None:
            where[t.index] = t.hart
            load[t.hart] += Fraction(t.C, t.T)
    if any(u > 1 for u in load):
        return None
    # First-fit decreasing on the nominal C/T; sorted() is stable, so equal
    # utilizations keep their input order.
    for t in sorted((t for t in tasks if t.hart is None), key=lambda t: -Fraction(t.C, t.T)):
        u = Fraction(t.C, t.T)
        for h in range(harts):
            if load[h] + u <= 1:
                where[t.index] = h
                load[h] += u
                break
        else:
            return None
    return where


class Job:
    def __init__(self, task, number, release, deadline, demand, budget):
        self.task = task
        self.number = number
        self.release = release
        self.deadline = deadline
        self.left = demand  # execution still wanted, in time units
        self.budget = budget  # None under fp
        self.missed = False
        # With the Run 2 columns: the demand in ns, rounded up to steps once.
        self.ns = None
        self.ran = 0
        if task.base_ns is not None:
            self.ns = task.base_ns + (task.over_ns if task.overruns(number) else 0)
            self.left = -(-self.ns // STEP_NS)

    def charge(self, ns):
        """Add a release charge; the demand is rounded up once, as a whole."""
        self.ns += ns
        self.left = -(-self.ns // STEP_NS) - self.ran


class Hart:
    """One hart's tasks, simulated on their own."""

    def __init__(self, hart, tasks, policy, late, hyperperiods, actions):
        self.hart = hart
        self.policy = policy
        self.late = late
        self.stop = hyperperiods * math.lcm(*(t.T for t in tasks))
        self.state = {}
        for t in tasks:
            self.state[t.index] = {
                "task": t,
                "C": t.C,
                "T": t.T,
                "D": t.D,
                "next": t.offset,
                "jobs": 0,
                "pending": None,
                "removed": False,
            }
        self.actions = actions
        self.ready = []
        self.running = None
        self.out = []

    def emit(self, t, kind, job):
        self.out.append((t, self.hart, len(self.out), kind, job.task.name, job.number))

    def order(self, job):
        if self.policy == "edf":
            return (job.deadline, job.task.index, job.release)
        return (-job.task.priority, job.task.index, job.release)

    def by_index(self, jobs):
        return sorted(jobs, key=lambda j: (j.task.index, j.release))

    def busy(self, t):
        if self.ready:
            return True
        if any(a.time >= t for a in self.actions):
            return True
        return any(not s["removed"] and s["next"] < self.stop for s in self.state.values())

    def step(self, t):
        # Deduct the unit [t-1, t).
        job = self.running
        if job is not None:
            job.left -= 1
            job.ran += 1
            if job.budget is not None:
                job.budget -= 1
        # Completion.
        if job is not None and job.left == 0:
            self.emit(t, COMPLETE, job)
            self.ready.remove(job)
        # Deadline.
        for j in self.by_index(j for j in self.ready if j.deadline == t and not j.missed):
            self.emit(t, MISS, j)
            if self.late == "discard":
                self.ready.remove(j)
            else:
                j.missed = True
        # Exhaustion: only the job that just ran can reach budget 0.
        if job is not None and job in self.ready and job.budget == 0:
            self.emit(t, DEPLETE, job)
            self.emit(t, THROTTLE, job)
            self.ready.remove(job)
        # Release. A release of another task finds `job` running when it ran
        # [t-1, t) and is still pending (not complete, discarded or throttled).
        found = job if job is not None and job in self.ready and job.ns is not None else None
        for s in sorted(self.state.values(), key=lambda s: s["task"].index):
            if s["removed"] or s["next"] != t or t >= self.stop:
                continue
            if s["pending"] is not None:
                s["C"], s["T"] = s["pending"]
                s["D"] = s["T"]
                s["pending"] = None
            s["jobs"] += 1
            task = s["task"]
            demand = task.demand(s["jobs"], s["C"])
            budget = s["C"] if self.policy == "edf" else None
            new = Job(task, s["jobs"], t, t + s["D"], demand, budget)
            self.ready.append(new)
            self.emit(t, RELEASE, new)
            if found is not None and found.task is not task:
                found.charge(found.task.charge_ns)
            s["next"] = t + s["T"]
        # Runtime changes, after every event at t.
        while self.actions and self.actions[0].time == t:
            self.apply(self.actions.pop(0))
        # Dispatch.
        prev = self.running
        nxt = min(self.ready, key=self.order) if self.ready else None
        if nxt is not prev:
            if prev is not None and prev in self.ready:
                self.emit(t, PREEMPT, prev)
            if nxt is not None:
                self.emit(t, RUN, nxt)
        self.running = nxt

    def apply(self, action):
        s = self.state[action.task.index]
        if s["removed"]:
            raise InputError(
                f"actions line {action.lineno}: task {action.task.name} was already removed"
            )
        if action.op == "remove":
            s["removed"] = True
            s["pending"] = None
            self.ready = [j for j in self.ready if j.task is not action.task]
            if self.running is not None and self.running.task is action.task:
                self.running = None
            return
        if self.policy == "edf":
            load = Fraction(action.Q, action.T)
            for other in self.state.values():
                if other is s or other["removed"]:
                    continue
                c, period = other["pending"] or (other["C"], other["T"])
                load += Fraction(c, period)
            if load > 1:
                raise InputError(
                    f"actions line {action.lineno}: modify of {action.task.name} "
                    "fails admission on its hart (EBUSY)"
                )
        task = action.task
        if task.every and (action.Q * task.over_p) % task.over_q:
            raise InputError(
                f"actions line {action.lineno}: Q*p/q = {action.Q}*{task.over_p}/"
                f"{task.over_q} is not an integer"
            )
        s["pending"] = (action.Q, action.T)

    def run(self):
        t = 0
        while self.busy(t):
            self.step(t)
            t += 1
        return self.out


def simulate(tasks, where, args, actions):
    out = []
    for h in sorted(set(where.values())):
        mine = [t for t in tasks if where[t.index] == h]
        acts = [a for a in actions if where[a.task.index] == h]
        out.extend(Hart(h, mine, tasks[0].policy, args.late, args.hyperperiods, acts).run())
    out.sort(key=lambda e: (e[0], e[1], e[2]))
    return [f"t={t} hart={h} ev={EV_NAME[k]} task={name} job={job}" for t, h, _, k, name, job in out]


def main(argv):
    ap = argparse.ArgumentParser(
        prog="edf-model.py",
        description="Unit-step model of fixed-priority and partitioned EDF scheduling.",
    )
    ap.add_argument("--late", choices=("discard", "continue"), default="discard")
    ap.add_argument("--hyperperiods", type=int, default=10, metavar="N")
    ap.add_argument("--harts", type=int, default=1, metavar="M")
    ap.add_argument("--actions", metavar="ACTIONS.tsv")
    ap.add_argument("file", metavar="FILE.tsv")
    args = ap.parse_args(argv)
    try:
        if args.hyperperiods < 1:
            raise InputError("--hyperperiods must be at least 1")
        if args.harts < 1:
            raise InputError("--harts must be at least 1")
        tasks = read_tasks(args.file)
        actions = read_actions(args.actions, tasks) if args.actions else []
        where = place(tasks, args.harts)
        lines = []
        if where is None:
            lines.append("reject reason=EBUSY")
        else:
            for a in actions:
                if a.hart != where[a.task.index]:
                    raise InputError(
                        f"actions line {a.lineno}: hart {a.hart} is not the hart "
                        f"of {a.task.name} ({where[a.task.index]})"
                    )
            if tasks[0].policy == "edf":
                for t in tasks:
                    lines.append(f"admit hart={where[t.index]} task={t.name}")
            lines.extend(simulate(tasks, where, args, actions))
    except InputError as e:
        print(f"edf-model: {e}", file=sys.stderr)
        return 2
    sys.stdout.write("".join(line + "\n" for line in lines))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
