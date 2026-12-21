#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Self-tests for scripts/edf-model.py (Task D), run by `make check-edf-model`.
#
# Every fixture in scripts/edf-model-fixtures/ is run twice with its arguments
# below; both runs must exit 0 and print exactly NAME.expected, byte for byte.
# The expected files are the model's own output, so the scheduling facts they
# must show (Starting point, Model; Task D) are also checked on their own:
# miss counts and times, completion order, throttling, admission and
# placement, and the runtime actions.
#
#   scripts/edf-model-test.sh            check
#   scripts/edf-model-test.sh --update   rewrite every NAME.expected, then check
set -eu

root=$(CDPATH='' cd -- "$(dirname "$0")/.." && pwd)
model="${EDF_MODEL:-$root/scripts/edf-model.py}"
fix="$root/scripts/edf-model-fixtures"
update=0
case "${1-}" in
    --update) update=1 ;;
    '') ;;
    *)
        echo "usage: $0 [--update]" >&2
        exit 2
        ;;
esac

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
failed=0

fail()
{
    echo "FAIL: $*" >&2
    failed=1
}

# Fixture name and model arguments, one per line; @/ stands for the fixture
# directory. rm-w2 and edf-w2 are the two files (one per policy) of the
# specification's rm-edf-w2 row.
fixtures='rm-w1
edf-w1
rm-w2
edf-w2
tie
overrun
overload
w5 --harts 2
w6 --harts 2
w7 --harts 2
modify-running --actions @/modify-running-actions.tsv
remove-running --actions @/remove-running-actions.tsv
release-charge --harts 2'

# Every task file in the directory is listed above.
for f in "$fix"/*.tsv; do
    name=$(basename "$f" .tsv)
    case "$name" in *-actions) continue ;; esac
    printf '%s\n' "$fixtures" | grep -q "^$name\( \|\$\)" ||
        fail "$name.tsv is not listed in $0"
done

# Run each fixture twice; compare the two runs and the expected output. The
# loop reads from a file, not a pipe, so that fail() sets $failed here.
printf '%s\n' "$fixtures" >"$work/list"
while read -r name args; do
    # shellcheck disable=SC2086 # args is a word list
    set -- $(printf '%s' "$args" | sed "s|@/|$fix/|g")
    rc=0
    python3 "$model" "$@" "$fix/$name.tsv" >"$work/$name.out" 2>"$work/$name.err" || rc=$?
    rc2=0
    python3 "$model" "$@" "$fix/$name.tsv" >"$work/$name.out2" 2>/dev/null || rc2=$?
    if [ "$rc" -ne 0 ] || [ "$rc2" -ne 0 ]; then
        fail "$name: the model exited $rc and $rc2: $(cat "$work/$name.err")"
        continue
    fi
    cmp -s "$work/$name.out" "$work/$name.out2" || fail "$name: two runs differ"
    if [ "$update" -eq 1 ]; then
        cp "$work/$name.out" "$fix/$name.expected"
    elif ! cmp -s "$work/$name.out" "$fix/$name.expected"; then
        fail "$name: output differs from $name.expected"
        diff "$fix/$name.expected" "$work/$name.out" | head -n 20 >&2 || true
    fi
    # Every line follows the output contract.
    if grep -v -E \
        -e '^t=[0-9]+ hart=[0-9]+ ev=(release|run|preempt|complete|miss|deplete|throttle) task=[^ ]+ job=[1-9][0-9]*$' \
        -e '^admit hart=[0-9]+ task=[^ ]+$' -e '^reject reason=EBUSY$' \
        "$work/$name.out" | grep -q .; then
        fail "$name: a line outside the output contract"
    fi
done <"$work/list"

out()
{
    cat "$work/$1.out" 2>/dev/null || true
}

# count NAME PATTERN: lines of NAME's output matching PATTERN.
count()
{
    out "$1" | grep -c -- "$2" || true
}

expect_count()
{
    got=$(count "$1" "$2")
    [ "$got" -eq "$3" ] || fail "$1: expected $3 lines matching '$2', got $got"
}

first()
{
    out "$1" | grep -m1 -- "$2" || true
}

# (2,5),(4,7): rate-monotonic misses on task 2, first at t=7, 10 times in 350
# units; EDF never misses, and its first three completions are at 2, 6, 8.
[ "$(first rm-w1 ' ev=miss ')" = 't=7 hart=0 ev=miss task=t2 job=1' ] ||
    fail "rm-w1: first miss is '$(first rm-w1 ' ev=miss ')'"
expect_count rm-w1 ' ev=miss task=t2 ' 10
expect_count rm-w1 ' ev=miss ' 10
expect_count rm-w1 '^admit ' 0
expect_count edf-w1 ' ev=miss ' 0
times=$(out edf-w1 | grep ' ev=complete ' | head -n 3 | sed 's/^t=\([0-9]*\) .*/\1/' | tr '\n' ' ')
[ "$times" = "2 6 8 " ] || fail "edf-w1: first completions at '$times', expected '2 6 8 '"
# 10 hyperperiods of 35: 70 jobs of task 1 and 50 of task 2.
expect_count edf-w1 ' ev=release task=t1 ' 70
expect_count edf-w1 ' ev=release task=t2 ' 50

# (3,6),(4,9): rate-monotonic misses first at t=9 on task 2, 10 times; EDF
# never.
[ "$(first rm-w2 ' ev=miss ')" = 't=9 hart=0 ev=miss task=t2 job=1' ] ||
    fail "rm-w2: first miss is '$(first rm-w2 ' ev=miss ')'"
expect_count rm-w2 ' ev=miss ' 10
expect_count edf-w2 ' ev=miss ' 0

# (2,4),(2,4) with equal offsets: in every period the lower task index runs
# and completes first.
order=$(out tie | grep ' ev=complete ' | sed 's/.* task=\([^ ]*\) .*/\1/' | tr '\n' ' ')
[ "$order" = "t1 t2 t1 t2 t1 t2 t1 t2 t1 t2 t1 t2 t1 t2 t1 t2 t1 t2 t1 t2 " ] ||
    fail "tie: completion order '$order'"
[ "$(first tie ' ev=run ')" = 't=0 hart=0 ev=run task=t1 job=1' ] ||
    fail "tie: first run is '$(first tie ' ev=run ')'"

# Task 1 runs 3 against a budget of 2: it depletes and is throttled at 2 on
# every one of its 70 jobs, never completes and never misses; task 2 never
# misses.
expect_count overrun ' ev=deplete task=t1 ' 70
expect_count overrun ' ev=throttle task=t1 ' 70
expect_count overrun ' ev=complete task=t1 ' 0
expect_count overrun ' ev=miss ' 0
expect_count overrun ' ev=throttle task=t2 ' 0
[ "$(out overrun | grep ' task=t1 job=1$' | grep -v release | head -n 3 | tr '\n' '|')" = \
    't=0 hart=0 ev=run task=t1 job=1|t=2 hart=0 ev=deplete task=t1 job=1|t=2 hart=0 ev=throttle task=t1 job=1|' ] ||
    fail "overrun: job 1 of task 1 does not run [0, 2) and then deplete and throttle at 2"

# Rejections: one line, no admit line and no event.
for name in overload w7; do
    [ "$(out "$name")" = "reject reason=EBUSY" ] ||
        fail "$name: output is not the single line 'reject reason=EBUSY'"
done

# W6 is placed exactly as W5, and W5 misses nothing.
cmp -s "$work/w5.out" "$work/w6.out" || fail "w6: output differs from w5 (placement)"
expect_count w5 '^admit hart=0 task=w1' 2
expect_count w5 '^admit hart=1 task=w2' 2
expect_count w5 ' ev=miss ' 0

# Each hart of W5 behaves as its set alone: rebuild each hart's tasks as a
# one-hart file and compare the events, with the hart number rewritten.
for h in 0 1; do
    awk -F '\t' -v OFS='\t' -v h="$h" \
        '/^#/ { next } $1 == "name" { print; next } $10 == h { $10 = 0; print }' \
        "$fix/w5.tsv" >"$work/w5-alone-$h.tsv"
    python3 "$model" "$work/w5-alone-$h.tsv" | grep ' ev=' |
        sed "s/ hart=0 / hart=$h /" >"$work/alone-$h" || true
    out w5 | grep " hart=$h ev=" >"$work/w5-$h" || true
    [ -s "$work/w5-$h" ] && cmp -s "$work/alone-$h" "$work/w5-$h" ||
        fail "w5: hart $h differs from its set alone"
done
# Each hart releases for 10 hyperperiods of its own set: 3,500 ms on hart 0
# (70 and 50 jobs), 1,800 ms on hart 1 (30 and 20 jobs).
expect_count w5 ' ev=release task=w1a ' 70
expect_count w5 ' ev=release task=w1b ' 50
expect_count w5 ' ev=release task=w2a ' 30
expect_count w5 ' ev=release task=w2b ' 20

# modify at t=3 while job 1 of t2 runs: job 1 keeps its deadline 7 and
# completes at 6; the next release is at 7 (old T) and later ones follow the
# new T of 10.
rel=$(out modify-running | grep ' ev=release task=t2 ' | head -n 4 | sed 's/^t=\([0-9]*\) .*/\1/' | tr '\n' ' ')
[ "$rel" = "0 7 17 27 " ] || fail "modify-running: t2 released at '$rel', expected '0 7 17 27 '"
expect_count modify-running 't=6 hart=0 ev=complete task=t2 job=1' 1
expect_count modify-running ' ev=miss ' 0

# remove at t=3 while job 1 of t2 runs: no event of t2 after its removal.
late=$(out remove-running | grep ' task=t2 ' | sed 's/^t=\([0-9]*\) .*/\1/' | awk '$1 > 3' | head -n 1)
[ -z "$late" ] || fail "remove-running: an event of t2 at t=$late, after its removal at 3"
expect_count remove-running ' ev=release task=t2 ' 1
expect_count remove-running ' ev=complete task=t2 ' 0
expect_count remove-running ' ev=complete task=t1 ' 70

# Run 2 columns, in rdtime steps (release-charge.tsv):
# - hart 0: t2 job 1 is found running by the releases of t1 at 20, 40 and 60;
#   5,000 + 3 x 150 ns rounds up once to 55 steps (not 50 + 3 x 2), so it
#   completes at 67. t1 job 5 wants 5 steps against a budget of 4 and
#   depletes at 84.
# - hart 1: the releases at 0 charge nothing; u3 job 1 completes at 50 as u1
#   is released (a tie, no charge); u2 job 2 is found running at 80 and 100,
#   3,300 ns = 33 steps, completes at 103; at 160 u2 job 3 is preempted, so
#   only the running u1 job 4 is charged (completes at 167) and u2 job 3
#   completes at 189.
for line in 't=67 hart=0 ev=complete task=t2 job=1' \
    't=84 hart=0 ev=throttle task=t1 job=5' \
    't=50 hart=1 ev=complete task=u3 job=1' \
    't=103 hart=1 ev=complete task=u2 job=2' \
    't=167 hart=1 ev=complete task=u1 job=4' \
    't=189 hart=1 ev=complete task=u2 job=3'; do
    expect_count release-charge "^$line\$" 1
done
expect_count release-charge ' ev=throttle task=t1 ' 10
expect_count release-charge ' ev=miss ' 0

# Invalid inputs exit 2 with a message; a rejected set is valid and exits 0.
bad()
{
    label=$1
    shift
    rc=0
    python3 "$model" "$@" >/dev/null 2>"$work/bad.err" || rc=$?
    if [ "$rc" -ne 2 ] || [ ! -s "$work/bad.err" ]; then
        fail "invalid input ($label) exited $rc, expected 2 with a message"
    fi
}
cut -f 1-9 "$fix/edf-w1.tsv" >"$work/bad-header.tsv"
bad "missing column" "$work/bad-header.tsv"
awk -F '\t' -v OFS='\t' '$1 == "w1a" { $6 = "fp"; $10 = 0 } $10 == "any" { $10 = 0 } { print }' \
    "$fix/w6.tsv" >"$work/bad-mixed.tsv"
bad "mixed policies" "$work/bad-mixed.tsv"
awk -F '\t' -v OFS='\t' '$6 == "edf" { $6 = "fp" } { print }' "$fix/w6.tsv" >"$work/bad-fp-any.tsv"
bad "fp with hart any" --harts 2 "$work/bad-fp-any.tsv"
bad "hart beyond --harts" "$fix/w5.tsv"
printf 'time\ttask\toperation\tQ\tT\thart\n3\tt2\tmodify\t4\t5\t0\n' >"$work/bad-actions.tsv"
bad "modify failing admission" --actions "$work/bad-actions.tsv" "$fix/modify-running.tsv"
printf 'time\ttask\toperation\tQ\tT\thart\n3\tt2\tremove\t-\t-\t1\n' >"$work/bad-hart.tsv"
bad "action on another hart" --actions "$work/bad-hart.tsv" "$fix/remove-running.tsv"
awk -F '\t' -v OFS='\t' '$1 == "t1" { $8 = "3/2" } { print }' "$fix/release-charge.tsv" >"$work/bad-factor.tsv"
bad "overrun factor with base_ns" "$work/bad-factor.tsv"

if [ "$failed" -ne 0 ]; then
    echo "edf-model-test: FAIL" >&2
    exit 1
fi
if [ "$update" -eq 1 ]; then
    echo "edf-model-test: expected outputs rewritten; PASS"
else
    echo "edf-model-test: PASS"
fi
