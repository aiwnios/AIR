#!/bin/sh
set -eu
cc=$1
ref=$2
fe=${3:-}
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Default (unoptimized) keeps every file-scope object.
"$cc" -std=gnu11 -O0 -c "$base/test.c" -o "$tmp/default.o"
nm "$tmp/default.o" | grep -qw unused_array
nm "$tmp/default.o" | grep -qw unused_inline_data

# -O2 enables --prune-orphan-statics: storage no instruction, assembler
# spelling or metadata can reach is removed.
"$cc" -std=gnu11 -O2 -c "$base/test.c" -o "$tmp/pruned.o"
if nm "$tmp/pruned.o" | grep -qw unused_array; then exit 1; fi
if nm "$tmp/pruned.o" | grep -qw unused_inline_data; then exit 1; fi
for s in asm_data retained_data kept_section asm_named_obj referenced_data kept_live; do
    nm "$tmp/pruned.o" | grep -qw "$s" || exit 1
done

# Nothing is dead: the frontend object is byte-identical with the pass on/off.
if [ -n "$fe" ]; then
    "$fe" -O2 --emit-air-obj --air-schedule=egraph -o "$tmp/live-off.o" "$base/live.c"
    "$fe" -O2 --prune-orphan-statics --emit-air-obj --air-schedule=egraph -o "$tmp/live-on.o" "$base/live.c"
    cmp "$tmp/live-off.o" "$tmp/live-on.o"
fi

# Both variants still link and run.
"$ref" "$tmp/default.o" -o "$tmp/default"
"$tmp/default"
"$ref" "$tmp/pruned.o" -o "$tmp/pruned"
"$tmp/pruned"
