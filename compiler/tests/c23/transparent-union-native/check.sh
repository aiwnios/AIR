#!/bin/sh
set -eu
NOHOST=$1
HOST=$2
DIR=$(dirname "$0")
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
for opt in -O0 -O2; do
    "$NOHOST" -std=gnu11 "$opt" -c "$DIR/callee.c" -o "$TMP/air-callee.o"
    "$HOST" -std=gnu11 "$opt" -c "$DIR/callee.c" -o "$TMP/host-callee.o"
    "$NOHOST" -std=gnu11 "$opt" -c "$DIR/caller.c" -o "$TMP/air-caller.o"
    "$HOST" -std=gnu11 "$opt" -c "$DIR/caller.c" -o "$TMP/host-caller.o"
    "$HOST" "$TMP/air-callee.o" "$TMP/host-caller.o" -o "$TMP/host-to-air"
    "$HOST" "$TMP/host-callee.o" "$TMP/air-caller.o" -o "$TMP/air-to-host"
    "$TMP/host-to-air"
    "$TMP/air-to-host"
done
printf '#include "u.h"\nint bad(void) { return f(1.0, 0); }\n' >"$TMP/invalid.c"
if "$NOHOST" -std=gnu11 -I"$DIR" -fsyntax-only "$TMP/invalid.c" 2>"$TMP/err"; then
    echo "accepted an argument matching no union member" >&2
    exit 1
fi
grep -q 'does not match a transparent_union member' "$TMP/err"
