#!/bin/sh
# A restricted stack distinguishes lexical restore from cumulative allocation.
set -eu
candidate=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for opt in O0 O2; do
    for name in typeof_vla vm_typedef_once vla_empty vla_indirection \
                vla_extent_paths vla_goto_reentry vla_control_scope vla_stack_scope vla_longjmp; do
        "$candidate" -std=c23 -pedantic-errors -"$opt" "$here/run/$name.c" -o "$tmp/probe"
        (ulimit -s 256; "$tmp/probe")
        printf 'PASS: %s -%s\n' "$name" "$opt"
    done
done
