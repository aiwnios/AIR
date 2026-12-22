#!/bin/sh
set -eu
native=$1
gcc=$2
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/invalid.c" <<'C'
void overlaps(int n) {
    switch (n) {
    case 3 ... 8: break;
    case 4: break;
    case 1 ... 5: break;
    }
}
void bad_endpoint(int n) {
    switch (n) {
    case 1 ... n: break;
    }
}
C
cat >"$tmp/pedantic.c" <<'C'
void ext(unsigned n) {
    switch (n) {
    case -2 ... -1: break;
    case 10 ... 9: break;
    }
}
C
cat >"$tmp/sentinel.c" <<'C'
struct info;
static int pick(unsigned long key) {
    switch (key) {
    case (unsigned long)(struct info *)0: return 5;
    case (unsigned long)(struct info *)1: return 7;
    case (unsigned long)(struct info *)-1: return 11;
    default: return 13;
    }
}
int main(void) {
    return !(pick(0)==5 && pick(1)==7 && pick(~0UL)==11 && pick(3)==13);
}
C
cat >"$tmp/not-sentinel.c" <<'C'
extern int object;
void f(unsigned long x, void *p) {
    switch(x) {
    case (unsigned long)&object: break;
    case (unsigned long)p: break;
    }
}
C
for cc in "$gcc" "$native"; do
    "$cc" -std=gnu11 -O2 "$tmp/sentinel.c" -o "$tmp/sentinel"
    "$tmp/sentinel"
    "$cc" -std=c23 -pedantic -fsyntax-only "$tmp/sentinel.c" 2>"$tmp/sentinel.log"
    test "$(grep -c 'warning: case label is not an integer constant expression' "$tmp/sentinel.log")" = 3
    if "$cc" -std=c23 -pedantic-errors -fsyntax-only "$tmp/sentinel.c" 2>"$tmp/sentinel.log"; then
        echo "accepted pointer-derived case under pedantic errors" >&2; exit 1
    fi
    if "$cc" -std=gnu11 -fsyntax-only "$tmp/not-sentinel.c" 2>"$tmp/sentinel.log"; then
        echo "accepted symbolic or runtime pointer as switch key" >&2; exit 1
    fi
    for opt in 0 2; do
        "$cc" -std=gnu23 -O"$opt" -w "$dir/subject.c" -o "$tmp/run"
        "$tmp/run"
    done

    if "$cc" -std=gnu23 -c "$tmp/invalid.c" -o "$tmp/invalid.o" >"$tmp/errors" 2>&1; then
        echo "accepted invalid/overlapping cases" >&2
        exit 1
    fi
    test ! -e "$tmp/invalid.o"
    grep -Eq ':4:[0-9]+: error: .*duplicate case value' "$tmp/errors"
    grep -Eq ':5:[0-9]+: error: .*duplicate .*overlapping' "$tmp/errors"
    grep -Eq ':10:[0-9]+: error: .*integer constant' "$tmp/errors"

    "$cc" -std=gnu23 -pedantic -Wno-c23-c2y-compat -fsyntax-only "$tmp/pedantic.c" >"$tmp/warnings" 2>&1
    if grep -q 'range expressions in switch statements' "$tmp/warnings"; then
        echo "emitted disabled C23/C2Y compatibility warning" >&2
        exit 1
    fi
    grep -Eq ':3:[0-9]+: warning: .*changes value' "$tmp/warnings"
    grep -Eq ':4:[0-9]+: warning: .*empty range specified' "$tmp/warnings"

    if "$cc" -std=c23 -pedantic-errors -c "$tmp/pedantic.c" -o "$tmp/pedantic.o" >"$tmp/errors" 2>&1; then
        echo "accepted pre-C2Y case range under pedantic errors" >&2
        exit 1
    fi
    test ! -e "$tmp/pedantic.o"
    grep -Eq ':3:[0-9]+: error: .*range expressions' "$tmp/errors"
    grep -Eq ':3:[0-9]+: error: .*changes value' "$tmp/errors"
    grep -Eq ':4:[0-9]+: error: .*range expressions' "$tmp/errors"
    grep -Eq ':4:[0-9]+: warning: .*empty range specified' "$tmp/errors"
done
