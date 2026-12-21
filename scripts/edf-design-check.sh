#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Check that every Task E cost the EDF design relies on appears both in
# docs/edf-design.md and as a `cost` in docs/evidence/edf-qemu/calibration.tsv
# (tab-separated, header row with a `cost` column).
set -eu

root=$(CDPATH='' cd -- "$(dirname "$0")/.." && pwd)
design="$root/docs/edf-design.md"
calib="$root/docs/evidence/edf-qemu/calibration.tsv"
costs="c_tick c_settimer c_cs c_kmax c_sys c_ipi"
failed=0

if [ ! -f "$design" ]; then
    echo "edf-design-check: missing $design" >&2
    exit 1
fi
if [ ! -f "$calib" ]; then
    echo "edf-design-check: missing $calib (Task E)" >&2
    exit 1
fi

col=$(head -n 1 "$calib" | tr '\t' '\n' | grep -n -x 'cost' | cut -d: -f1 || true)
if [ -z "$col" ]; then
    echo "edf-design-check: no 'cost' column in $calib" >&2
    exit 1
fi
calib_costs=$(tail -n +2 "$calib" | cut -f "$col" | sort -u)

for c in $costs; do
    if ! grep -q -w -- "$c" "$design"; then
        echo "edf-design-check: $c not in docs/edf-design.md" >&2
        failed=1
    fi
    if ! printf '%s\n' "$calib_costs" | grep -q -x -- "$c"; then
        echo "edf-design-check: $c not a cost in calibration.tsv" >&2
        failed=1
    fi
done

if [ "$failed" -ne 0 ]; then
    echo "edf-design-check: FAIL" >&2
    exit 1
fi
echo "edf-design-check: PASS"
