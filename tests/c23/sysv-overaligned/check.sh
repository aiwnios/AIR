#!/bin/sh
set -eu
AIR=$1
HOST=$2
D=$(dirname "$0")
STD=${ABI_TEST_STD:-c17}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
"$HOST" -c "$D/entry.S" -o "$T/raw.o"
for opt in -O0 -O2 -O3; do
    for side in caller callee; do
        "$AIR" -std="$STD" "$opt" -c "$D/$side.c" -o "$T/air$side.o"
        "$HOST" -std="$STD" "$opt" -c "$D/$side.c" -o "$T/host$side.o"
    done
    # Also exercise a dynamically sized AIR frame; this avoids depending on a
    # host compiler aligning its own VLA calls correctly (older Clang does not).
    "$AIR" -std="$STD" "$opt" -DTEST_DYNAMIC_FRAME -c "$D/caller.c" -o "$T/vlacaller.o"
    for pair in 'host host' 'air host' 'host air' 'air air' 'vla host' 'vla air'; do
        set -- $pair
        "$HOST" "$T/${1}caller.o" "$T/${2}callee.o" "$T/raw.o" -o "$T/probe"
        "$T/probe" || { rc=$?; echo "$opt: $1 caller -> $2 callee failed $rc" >&2; exit "$rc"; }
        echo "$opt: $1 caller -> $2 callee OK"
    done
done
