#!/bin/sh
set -eu
candidate=$1
host=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat >"$tmp/value.c" <<'C'
static const int base=11;
static const unsigned converted=(unsigned)base+9u;
static const signed short negative=-5;
static int scalar=base*2 + negative;

struct Tuple { unsigned field : 5; int other; const int *address; };
static const struct Tuple global={converted,(base>5 ? base : 5)+negative,&base};

static int nested(void) {
    static const int local=47;
    static const struct Tuple rows[]={{local>>2,local,&local},{base,local+base,&base}};
    return rows[0].field+(rows[0].other!=*rows[0].address)*1000+
           rows[1].other+(rows[1].field!=*rows[1].address)*1000;
}

int main(void) {
    if(scalar!=17||global.field!=20||global.other!=6||global.address!=&base)
        return 1;
    return nested()!=69;
}
C
for std in c17 c23; do
    for opt in -O0 -O2; do
        "$host" -std="$std" -pedantic-errors "$opt" "$tmp/value.c" -o "$tmp/gcc"
        "$candidate" -std="$std" -pedantic-errors "$opt" -c "$tmp/value.c" -o "$tmp/value.o"
        "$host" "$tmp/value.o" -o "$tmp/air"
        "$tmp/gcc"
        "$tmp/air"
    done
done
reject() {
    printf '%s\n' "$1" >"$tmp/bad.c"
    for cc in "$host" "$candidate"; do
        if "$cc" -std=c23 -pedantic-errors -c "$tmp/bad.c" -o "$tmp/bad.o" 2>"$tmp/errors"; then
            echo "accepted a nonconstant initializer or ICE: $1" >&2
            exit 1
        fi
    done
}
reject 'static const int value=17; _Static_assert(value==17);'
reject 'static const int value=17; enum { invalid=value };'
reject 'static const int value=17; int invalid[value];'
reject 'static const int value=17; int f(int x){switch(x){case value:return 0;default:return 1;}}'
reject 'static const volatile int value=17; int invalid=value;'
reject 'static int value=17; int invalid=value;'
reject 'static const int value; int invalid=value; static const int value=17;'
reject 'static const int value=value; int f(void){return value;}'
