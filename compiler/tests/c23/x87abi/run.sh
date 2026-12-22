#!/bin/sh
# Independently compile and link the two sides; no LTO and no shared front-end assumptions.
set -eu
: "${CANDIDATE:?set CANDIDATE to the AIR C23 driver}"
for host in gcc clang; do
    if ! command -v "$host" >/dev/null 2>&1; then
        printf 'SKIP: %s is unavailable\n' "$host"
        exit 77
    fi
done
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in O0 O2; do
    "$CANDIDATE" -std=c23 -"$opt" -c "$here/air.c" -o "$tmp/air.o"
    for host in gcc clang; do
        "$host" -std=c23 -"$opt" -c "$here/host.c" -o "$tmp/host.o"
        "$host" "$tmp/host.o" "$tmp/air.o" ${AIRCC_RUNTIME:+"$AIRCC_RUNTIME"} -Wl,-z,text -lm -o "$tmp/test"
        "$tmp/test"
        printf '%s\n' "PASS: $host ↔ AIR -$opt"
    done
done
