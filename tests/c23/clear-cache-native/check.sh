#!/bin/sh
set -eu
candidate=$1
host=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat >"$tmp/direct.c" <<'C'
#if !__has_builtin(__builtin___clear_cache) || __has_builtin(__builtin_clear_cache)
#error incorrect clear_cache advertisement
#endif
_Static_assert(_Generic(&__builtin___clear_cache, void(*)(void *,void *):1, default:0));
static int a, b;
static unsigned begin_calls, end_calls;
static void *begin(void) { ++begin_calls; return &a; }
static void *end(void) { ++end_calls; return &b; }
int main(void) {
    __builtin___clear_cache(begin(), end());
    __builtin___clear_cache(end(), begin());
    return begin_calls != 2 || end_calls != 2;
}
C
cat >"$tmp/address.c" <<'C'
void (*clear_cache_address)(void*,void*)=__builtin___clear_cache;
void (*other_clear_cache_address(void))(void*,void*);
void direct_clear(void *, void *);
int check_address(void) { return clear_cache_address == other_clear_cache_address(); }
C
cat >"$tmp/other.c" <<'C'
void (*other_clear_cache_address(void))(void*,void*) { return __builtin___clear_cache; }
void direct_clear(void *b, void *e) { __builtin___clear_cache(b,e); }
C
cat >"$tmp/jit.c" <<'C'
#define _GNU_SOURCE
#include <sys/mman.h>
#include <string.h>
extern void (*clear_cache_address)(void*,void*);
extern int check_address(void);
extern void direct_clear(void*,void*);
typedef int (*compiled_fn)(void);
int main(void) {
    unsigned char *p=mmap(0,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(p==MAP_FAILED||!check_address())return 1;
    unsigned char code[]={0xb8,42,0,0,0,0xc3}; /* mov $42,%eax; ret */
    memcpy(p,code,sizeof code);
    direct_clear(p,p+sizeof code);
    if(mprotect(p,4096,PROT_READ|PROT_EXEC)||((compiled_fn)p)()!=42)return 2;
    if(mprotect(p,4096,PROT_READ|PROT_WRITE))return 3;
    p[1]=43;
    clear_cache_address(p,p+sizeof code);
    if(mprotect(p,4096,PROT_READ|PROT_EXEC)||((compiled_fn)p)()!=43)return 4;
    return munmap(p,4096)!=0;
}
C
for opt in -O0 -O2; do
    "$candidate" -std=c23 -ffreestanding -fno-builtin "$opt" -c "$tmp/direct.c" -o "$tmp/direct.o"
    if nm -u "$tmp/direct.o" | grep -q __clear_cache; then
        echo 'an x86-64 direct clear-cache call must not require a runtime symbol' >&2
        exit 1
    fi
    "$host" "$tmp/direct.o" -o "$tmp/direct"
    "$tmp/direct"
    for tu in address other; do
        "$candidate" -std=c23 "$opt" -fPIC -c "$tmp/$tu.c" -o "$tmp/$tu.o"
        nm --defined-only "$tmp/$tu.o" | grep -q ' __air_c23_clear_cache_x64$'
        objdump -d "$tmp/$tu.o" | grep -q '[[:space:]]cpuid[[:space:]]*$'
        if nm -u "$tmp/$tu.o" | grep -q __clear_cache; then
            echo 'unexpected dependency on the libgcc clear-cache symbol' >&2
            exit 1
        fi
    done
    objdump -d "$tmp/direct.o" | grep -q '[[:space:]]cpuid[[:space:]]*$'
    "$host" "$tmp/jit.c" "$tmp/address.o" "$tmp/other.o" -o "$tmp/address"
    "$tmp/address"
done
printf '%s\n' 'int plain(void) { return 42; }' >"$tmp/plain.c"
"$candidate" -std=c23 -O2 -c "$tmp/plain.c" -o "$tmp/plain.o"
if nm "$tmp/plain.o" | grep -q __air_c23_clear_cache_x64; then
    echo 'unused clear-cache helper emitted' >&2
    exit 1
fi
printf '%s\n' 'void bad(void) { __builtin___clear_cache((void *)0); }' >"$tmp/bad.c"
if "$candidate" -std=c23 -fsyntax-only "$tmp/bad.c" 2>"$tmp/errors"; then
    echo 'accepted an incomplete clear-cache call' >&2
    exit 1
fi
grep -q 'too few function arguments' "$tmp/errors"
