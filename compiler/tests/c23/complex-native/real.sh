#!/bin/sh
set -eu
candidate=$1
reference=$2
python=${3:-python3}
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for ld in '' -mlong-double-64; do
    for opt in -O0 -O2; do
        # Shell expansion of $ld intentionally omits the option for native LD80.
        for side in real real-host; do
            "$candidate" -std=gnu11 $ld "$opt" -c "$root/$side.c" -o "$tmp/air-$side.o"
            "$reference" -std=gnu11 $ld "$opt" -c "$root/$side.c" -o "$tmp/gcc-$side.o"
        done
        "$reference" $ld "$tmp/air-real.o" "$tmp/gcc-real-host.o" -o "$tmp/air-real"
        "$reference" $ld "$tmp/gcc-real.o" "$tmp/air-real-host.o" -o "$tmp/air-host"
        "$tmp/air-real"
        "$tmp/air-host"
    done
done
# A real projection must perform one volatile read (not zero, not both
# components), whereas boolean conversion observes both lanes.
"$candidate" -std=gnu11 -O2 --emit-cir "$root/real.c" -o "$tmp/real.cir"
"$python" - "$tmp/real.cir" <<'PY'
import sys
from pathlib import Path
s=Path(sys.argv[1]).read_text()
for fn,n in [('real_volatile',1),('truth_volatile',2)]:
    start=s.index('function @'+fn+'(')
    end=s.find('\nfunction @',start+1)
    body=s[start:end if end!=-1 else len(s)]
    assert sum('load' in x and 'volatile' in x for x in body.splitlines())==n,body
PY
for source in 'void *f(_Complex double z) {return (void *)z;}' \
              'double f(_Atomic(_Complex double) *z) {return (double)*z;}'; do
    printf '%s\n' "$source" > "$tmp/reject.c"
    if "$candidate" -std=gnu11 -S "$tmp/reject.c" -o "$tmp/reject.s" > "$tmp/diagnostics" 2>&1; then exit 1; fi
    grep -Eq 'invalid cast|native atomic complex projection is not implemented' "$tmp/diagnostics"
done

printf '%s\n' 'static int bad=(int)__builtin_complex(__builtin_inf(),0.0);' > "$tmp/reject.c"
if "$candidate" -std=gnu11 -S "$tmp/reject.c" -o "$tmp/reject.s" > "$tmp/diagnostics" 2>&1; then exit 1; fi
grep -q 'floating constant is out of range for integer conversion' "$tmp/diagnostics"
