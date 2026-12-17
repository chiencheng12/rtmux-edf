# EDF reference-model fixtures

Inputs for `scripts/edf-model.py`, checked by `scripts/edf-model-test.sh`
(`make check-edf-model`). Each `.tsv` file is one task set.

## Task set format

One task per line, tab-separated; blank lines and lines starting with `#` are
ignored. Task index is the line order (first task = index 1).

| Column | Meaning |
|--------|---------|
| name | task name, no whitespace |
| C | budget (execution time per job), integer units |
| T | period, integer units |
| D | relative deadline, integer units (D = T in every fixture) |
| offset | first release time, integer units |
| policy | `fp` or `edf` (one policy per file) |
| priority | fixed priority, larger runs first; ignored under `edf` |
| overrun | `-` for none, or `<exec>@<n>`: every n-th job (jobs counted from 1) wants `exec` units instead of C; `3@1` overruns every job |
| hart | hart number, or `any` for first-fit decreasing placement |

## Model command line

```
scripts/edf-model.py [--harts M] [--horizon N] [--late discard|continue] FILE.tsv
```

- `--harts M`: number of harts (default 1). Tasks marked `any` are placed by
  first-fit decreasing utilization over harts 0 to M-1, ties by task index.
- `--horizon N`: simulate [0, N). Default: 10 hyperperiods of the set.
- `--late`: what happens to a job still running at its deadline (default
  `discard`).

## Output contract

One line per event, ordered by time, then hart:

```
t=<int> hart=<h> ev=<release|run|preempt|complete|miss|deplete|throttle> task=<name> job=<k>
```

- Jobs are numbered from 1 per task.
- Ties go to the lower task index, then the earlier release.
- A job that exhausts its budget prints `deplete` and then `throttle` at the
  same time; it does not run again until its next release, and reaching its
  deadline produces no `miss` event (it was already reported as a throttle).
- At equal times events are ordered deadline (`miss`), then exhaustion
  (`deplete`, `throttle`), then `release`, then `complete`. A job whose
  execution ends at t meets a deadline at t: it prints `complete` at t and
  no `miss`. (Under fixed priority, (2,5),(4,7) has 10 jobs that end exactly
  at their deadline; the expected 10 misses count them as met.)
- If admission fails (per hart, sum of C/T > 1, or no first-fit decreasing
  placement exists), the model prints no events, writes one line
  `reject hart=<h|any> reason=<text>` and exits with status 3.
