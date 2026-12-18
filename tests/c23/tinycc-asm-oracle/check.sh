#!/bin/sh
# Usage: sh check.sh /absolute/path/to/aircc [gcc] [output-directory]
set -eu
candidate=$1
reference=${2:-gcc}
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "$#" -gt 2 ]; then
    out=$3
    mkdir "$out"
else
    out=$(mktemp -d)
fi
printf 'Evidence: %s\n' "$out"
run_one() {
    compiler=$1; arm=$2; number=$3
    stem=$out/$arm-$number
    if [ "$number" = 7 ]; then
        "$compiler" -std=gnu11 -O0 -fno-omit-frame-pointer -DCASE=7 \
            -c "$root/matrix.c" -o "$stem.o" >"$stem.log" 2>&1
    else
        "$compiler" -std=gnu11 -O0 -fno-omit-frame-pointer -DCASE="$number" \
            "$root/matrix.c" -o "$stem" >"$stem.log" 2>&1 &&
        timeout 5 "$stem" >"$stem.stdout" 2>"$stem.stderr"
    fi
}
"$reference" --version >"$out/gcc.version"
"$candidate" --version >"$out/air.version"
fail=0
for n in 1 2 3 4 5 6 7 8; do
    if ! run_one "$reference" gcc "$n"; then
        printf '%s GCC_ORACLE_FAILED\n' "$n"
        fail=1
        continue
    fi
    if [ "$n" = 7 ]; then
        if run_one "$candidate" air "$n"; then
            printf '%s UNSAFE_ACCEPTED_NOT_EXECUTED\n' "$n"
        else
            printf '%s UNSAFE_REJECTED_NOT_EXECUTED\n' "$n"
        fi
        continue
    fi
    if ! cmp "$out/gcc-$n.stdout" "$root/expected/$n.txt" >"$out/gcc-$n.cmp" 2>&1; then
        printf '%s GCC_ORACLE_DISAGREES_WITH_BASELINE\n' "$n"
        fail=1
        continue
    fi
    if ! run_one "$candidate" air "$n"; then
        printf '%s AIR_COMPILE_OR_RUNTIME_FAILURE\n' "$n"
        fail=1
    elif ! cmp "$out/gcc-$n.stdout" "$out/air-$n.stdout" >"$out/air-$n.cmp" 2>&1; then
        printf '%s AIR_OUTPUT_MISMATCH\n' "$n"
        fail=1
    else
        printf '%s PASS\n' "$n"
    fi
done
exit "$fail"
