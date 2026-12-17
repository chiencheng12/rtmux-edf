#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Self-tests for scripts/edf-model.py against the fixtures in tests/edf-model/
# (format and output contract in tests/edf-model/README.md). Every fixture is
# run twice and the two outputs must be byte-identical.
set -eu

root=$(CDPATH='' cd -- "$(dirname "$0")/.." && pwd)
model="${EDF_MODEL:-$root/scripts/edf-model.py}"
fix="$root/tests/edf-model"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
failed=0

fail()
{
    echo "FAIL: $*" >&2
    failed=1
}

# run NAME ARGS...: run the model twice into $work/NAME.out; record its exit
# status in $work/NAME.rc and check the two runs agree byte for byte.
run()
{
    name=$1
    shift
    rc=0
    python3 "$model" "$@" >"$work/$name.out" 2>"$work/$name.err" || rc=$?
    echo "$rc" >"$work/$name.rc"
    rc2=0
    python3 "$model" "$@" >"$work/$name.out2" 2>/dev/null || rc2=$?
    if [ "$rc" != "$rc2" ] || ! cmp -s "$work/$name.out" "$work/$name.out2"; then
        fail "$name: two runs differ"
    fi
}

# count NAME PATTERN: number of output lines of NAME matching PATTERN.
count()
{
    grep -c -- "$2" "$work/$1.out" || true
}

expect_count()
{
    got=$(count "$1" "$2")
    [ "$got" -eq "$3" ] || fail "$1: expected $3 lines matching '$2', got $got"
}

expect_ok()
{
    [ "$(cat "$work/$1.rc")" -eq 0 ] || fail "$1: model exited $(cat "$work/$1.rc")"
}

expect_reject()
{
    [ "$(cat "$work/$1.rc")" -eq 3 ] ||
        fail "$1: expected rejection (exit 3), got exit $(cat "$work/$1.rc")"
    grep -q '^reject ' "$work/$1.out" "$work/$1.err" ||
        fail "$1: no 'reject' line"
    [ "$(count "$1" ' ev=')" -eq 0 ] || fail "$1: rejected set still produced events"
}

# Output lines must all follow the contract.
check_format()
{
    if grep -v -E '^t=[0-9]+ hart=[0-9]+ ev=(release|run|preempt|complete|miss|deplete|throttle) task=[^ ]+ job=[1-9][0-9]*$' \
            "$work/$1.out" | grep -q .; then
        fail "$1: output line outside the contract"
    fi
}

# (2,5),(4,7) under fixed priority: first miss at t=7 on task 2, 10 misses in
# 350 units with discard, none on task 1.
run fp-25-47 --horizon 350 --late discard "$fix/fp-2-5-4-7.tsv"
expect_ok fp-25-47
check_format fp-25-47
first=$(grep -m1 ' ev=miss ' "$work/fp-25-47.out" || true)
case "$first" in
't=7 '*' task=t2 '*) ;;
*) fail "fp-25-47: first miss is '$first', expected t=7 on t2" ;;
esac
expect_count fp-25-47 ' ev=miss task=t2 ' 10
expect_count fp-25-47 ' ev=miss task=t1 ' 0

# The same set under EDF: first completions at 2, 6 and 8, no misses.
run edf-25-47 --horizon 350 "$fix/edf-2-5-4-7.tsv"
expect_ok edf-25-47
check_format edf-25-47
times=$(grep ' ev=complete ' "$work/edf-25-47.out" | head -n 3 |
    sed 's/^t=\([0-9]*\) .*/\1/' | tr '\n' ' ')
[ "$times" = "2 6 8 " ] || fail "edf-25-47: first completions at '$times', expected '2 6 8 '"
expect_count edf-25-47 ' ev=miss ' 0

# (3,6),(4,9): fixed priority misses first at t=9, 10 times in 10
# hyperperiods; EDF never.
run fp-36-49 --horizon 180 "$fix/fp-3-6-4-9.tsv"
expect_ok fp-36-49
first=$(grep -m1 ' ev=miss ' "$work/fp-36-49.out" || true)
case "$first" in
't=9 '*) ;;
*) fail "fp-36-49: first miss is '$first', expected t=9" ;;
esac
expect_count fp-36-49 ' ev=miss ' 10
run edf-36-49 --horizon 180 "$fix/edf-3-6-4-9.tsv"
expect_ok edf-36-49
expect_count edf-36-49 ' ev=miss ' 0

# (2,4),(2,4) with equal offsets: in every period the lower task index runs
# and completes first.
run tie --horizon 40 "$fix/edf-tie.tsv"
expect_ok tie
order=$(grep ' ev=complete ' "$work/tie.out" | sed 's/.* task=\([^ ]*\) .*/\1/' | tr '\n' ' ')
want=
i=0
while [ "$i" -lt 10 ]; do
    want="${want}t1 t2 "
    i=$((i + 1))
done
[ "$order" = "$want" ] || fail "tie: completion order '$order'"
first_run=$(grep -m1 ' ev=run ' "$work/tie.out" || true)
case "$first_run" in
't=0 '*' task=t1 '*) ;;
*) fail "tie: first run is '$first_run', expected t1 at t=0" ;;
esac

# Task 1 wants 3 units against a budget of 2 under EDF: throttled after 2
# units on every one of its 70 jobs in 350 units; task 2 never misses.
run overrun --horizon 350 "$fix/edf-overrun.tsv"
expect_ok overrun
check_format overrun
expect_count overrun ' ev=throttle task=t1 ' 70
expect_count overrun ' ev=deplete task=t1 ' 70
expect_count overrun ' ev=complete task=t1 ' 0
expect_count overrun ' ev=miss task=t1 ' 0
expect_count overrun ' ev=miss task=t2 ' 0
expect_count overrun ' ev=throttle task=t2 ' 0

# (3,5),(4,7): utilization 41/35, rejected.
run reject --horizon 350 "$fix/edf-reject.tsv"
expect_reject reject

# W6 is placed exactly as W5: identical output.
run w5 --harts 2 --horizon 3500 "$fix/w5.tsv"
run w6 --harts 2 --horizon 3500 "$fix/w6.tsv"
expect_ok w5
expect_ok w6
check_format w5
cmp -s "$work/w5.out" "$work/w6.out" || fail "w6: output differs from w5 (placement)"
expect_count w5 ' ev=miss ' 0

# Each hart of the partitioned run is identical to its set alone.
run w1 --horizon 3500 "$fix/w1.tsv"
run w2h1 --harts 2 --horizon 3500 "$fix/w2-hart1.tsv"
grep ' hart=0 ' "$work/w5.out" >"$work/w5-h0" || true
grep ' hart=1 ' "$work/w5.out" >"$work/w5-h1" || true
cmp -s "$work/w5-h0" "$work/w1.out" || fail "w5: hart 0 differs from W1 alone"
cmp -s "$work/w5-h1" "$work/w2h1.out" || fail "w5: hart 1 differs from W2 alone"

# W7: three tasks at 0.6 on 2 harts; no partition exists.
run w7 --harts 2 --horizon 3500 "$fix/w7.tsv"
expect_reject w7

if [ "$failed" -ne 0 ]; then
    echo "edf-model-test: FAIL" >&2
    exit 1
fi
echo "edf-model-test: PASS"
