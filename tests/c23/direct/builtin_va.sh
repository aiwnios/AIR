#!/bin/sh
# No bundled stdarg on the callee: same interface used by linux/stdarg.h.
# Usage: builtin_va.sh /absolute/path/to/aircc gcc
set -eu
cc=$1
ref=$2
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat >"$tmp/builtin.h" <<'SRC'
typedef __builtin_va_list va_list;
#define va_start(p,last) __builtin_va_start(p,last)
#define va_copy(d,s) __builtin_va_copy(d,s)
#define va_arg(p,T) __builtin_va_arg(p,T)
#define va_end(p) __builtin_va_end(p)
_Static_assert(sizeof(va_list)==24, "SysV va_list size");
_Static_assert(_Alignof(va_list)==8, "SysV va_list alignment");
SRC
for kind in vararg vararg_aggregate; do
    sed 's/^#include <stdarg.h>/#include "builtin.h"/' "$here/${kind}_callee.c" >"$tmp/callee.c"
    host="$here/${kind}_host.c"
    for opt in -O0 -O2; do
        "$cc" -I"$here" -std=gnu11 "$opt" -c "$tmp/callee.c" -o "$tmp/callee.o"
        "$ref" -std=gnu11 "$opt" "$host" "$tmp/callee.o" -o "$tmp/run"
        "$tmp/run"
        "$cc" -std=gnu11 "$opt" -c "$host" -o "$tmp/host.o"
        "$ref" -I"$here" -std=gnu11 "$opt" "$tmp/callee.c" "$tmp/host.o" -o "$tmp/run"
        "$tmp/run"
    done
done
