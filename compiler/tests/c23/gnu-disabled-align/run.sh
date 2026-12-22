#!/bin/sh
set -eu
cc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/test.c" <<'C'
int test(const volatile unsigned *p,unsigned n) {
    unsigned accum=0;
    for (unsigned i=0;i<n;++i) {
        if(p[i]==31) goto done;
        if(p[i]&1) accum+=p[i];
    }
done:
    return accum;
}
C
for opt in -O0 -O2; do
    "$cc" "$opt" -S "$tmp/test.c" -o "$tmp/base.s"
    for kind in jumps loops labels; do
        for flag in "-falign-$kind=1" "-fno-align-$kind"; do
            "$cc" "$opt" "$flag" -S "$tmp/test.c" -o "$tmp/test.s"
            cmp "$tmp/base.s" "$tmp/test.s"
        done
        for flag in "-falign-$kind" "-falign-$kind=16"; do
            if "$cc" "$opt" "$flag" -S "$tmp/test.c" -o "$tmp/test.s"; then exit 1; fi
        done
    done
done
