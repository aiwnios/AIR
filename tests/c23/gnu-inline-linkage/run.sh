#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for compiler in "$cc" "$ref"; do
    for tu in one two; do
        "$compiler" -std=gnu99 -O0 -fasynchronous-unwind-tables -c "$base/$tu.c" -o "$tmp/$tu.o"
        if nm -g --defined-only "$tmp/$tu.o" | grep -Eq ' (flags|external_default|required_inline)$'; then exit 1; fi
    done
    "$ref" "$base/host.c" "$tmp/one.o" "$tmp/two.o" -o "$tmp/test"
    "$tmp/test"
done

printf 'inline int plain(void){return 1;} extern inline int ext(void){return 2;}\n' >"$tmp/std.c"
for compiler in "$cc" "$ref"; do
    "$compiler" -std=gnu99 -O0 -c "$tmp/std.c" -o "$tmp/t.o"
    nm -g --defined-only "$tmp/t.o" | grep -Eq ' T ext$'
    if nm -g --defined-only "$tmp/t.o"|grep -Eq ' T plain$'; then exit 1; fi
    "$compiler" -std=gnu89 -O0 -c "$tmp/std.c" -o "$tmp/t.o"
    nm -g --defined-only "$tmp/t.o" | grep -Eq ' T plain$'
    if nm -g --defined-only "$tmp/t.o"|grep -Eq ' T ext$'; then exit 1; fi
    printf 'inline int f(void){return 9;} extern int f(void); int main(void){return f()!=9;}\n' >"$tmp/late.c"
    "$compiler" -std=c99 -O0 -c "$tmp/late.c" -o "$tmp/t.o"
    nm -g --defined-only "$tmp/t.o" | grep -Eq ' T f$'
    "$ref" "$tmp/t.o" -o "$tmp/test"
    "$tmp/test"
done

# Structured GNU extern always_inline remains an inline-only definition.
# Direct callers have no relocation, while taking its address still uses
# the separate external representation even in a TU with direct calls.
cat >"$tmp/inline-cfg-driver.c" <<'C'
int check_inline_cfg(void);
#ifdef ADDRESS_TAKEN
typedef unsigned char *Find(unsigned char *, unsigned long, unsigned char);
Find *inline_address(void);
unsigned char *inline_find(unsigned char *p, unsigned long n, unsigned char c) {
    return n && c ? p + n - 1 : 0;
}
#endif
int main(void) {
#ifdef ADDRESS_TAKEN
    unsigned char bytes[2] = {42, 99};
    if (inline_address() != &inline_find || inline_address()(bytes, 2, 42) != bytes + 1)
        return 7;
#endif
    return check_inline_cfg();
}
C
for compiler in "$cc" "$ref"; do
    for opt in -O0 -Os; do
        for flag in '' -DADDRESS_TAKEN; do
            "$compiler" -std=gnu11 "$opt" $flag -c "$base/structured.c" -o "$tmp/cfg.o"
            if nm -g --defined-only "$tmp/cfg.o" | grep -Eq ' inline_(find|add|narrow)$'; then exit 1; fi
            if nm -u "$tmp/cfg.o" | grep -Eq ' inline_(add|narrow)$'; then exit 1; fi
            if test -n "$flag"; then
                nm -u "$tmp/cfg.o" | grep -qw inline_find
            elif nm -u "$tmp/cfg.o" | grep -qw inline_find; then
                exit 1
            fi
            "$ref" $flag "$tmp/inline-cfg-driver.c" "$tmp/cfg.o" -o "$tmp/cfg"
            "$tmp/cfg"
        done
    done
done

# A GNU inline-only wrapper can call a real external function with addresses
# of record/union members, including an array-to-pointer conversion. Only an
# explicit use of the wrapper's address needs its external GNU definition.
cat >"$tmp/forward-driver.c" <<'C'
static unsigned picks;
unsigned char *pick_bytes(unsigned char *p,unsigned char *q,unsigned which){
    ++picks;
    return which?q:p;
}
int check_forward_bytes(void);
#ifdef ADDRESS_TAKEN
struct record;
typedef unsigned char *forward_fn(struct record *,unsigned);
forward_fn *forward_pointer(void);
unsigned char *forward_bytes(struct record *p,unsigned which){
    (void)p;(void)which;return 0;
}
#endif
int main(void){
#ifdef ADDRESS_TAKEN
    if(forward_pointer()!=forward_bytes||forward_pointer()(0,0))return 3;
#endif
    int fail=check_forward_bytes();
    return fail?fail:(picks!=2);
}
C
for compiler in "$cc" "$ref"; do
    for opt in -O0 -O2; do
        for flag in '' -DADDRESS_TAKEN; do
            "$compiler" -std=gnu11 "$opt" -fPIC $flag -c "$base/forward.c" -o "$tmp/forward.o"
            if nm --defined-only "$tmp/forward.o" | grep -qw forward_bytes; then exit 1;fi
            nm -u "$tmp/forward.o" | grep -q ' w pick_bytes$'
            if test -n "$flag"; then
                nm -u "$tmp/forward.o" | grep -qw forward_bytes
            elif nm -u "$tmp/forward.o" | grep -qw forward_bytes; then
                exit 1
            fi
            "$ref" $flag "$tmp/forward-driver.c" "$tmp/forward.o" -o "$tmp/forward"
            "$tmp/forward"
        done
    done
done
