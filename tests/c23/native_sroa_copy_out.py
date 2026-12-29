"""Exercise the private two-word copy-out proof through the native driver."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

ON = "--air-c-sroa-copy-out"
OFF = "--no-air-c-sroa-copy-out"

HEADER = r"""
typedef unsigned long U;
typedef struct { U a, b; } Pair;
typedef struct { const char *p; U pos; } Error;
typedef struct { U a[2]; } Array;
extern void *memcpy(void *, const void *, __SIZE_TYPE__);
"""

POSITIVE = r"""
__attribute__((noinline))
void snapshot(Pair *dst, U x) {
    Pair local;
    local.b = x + 3;
    local.a = x ^ 55;
    *dst = local;
}

__attribute__((noinline))
void indices(Array *dst, U x) {
    Array v;
    v.a[0] = x;
    v.a[1] = x + 1;
    v.a[(_Bool)2] = x + 3;
    *dst = v;
}

__attribute__((noinline))
U checked(U x) {
    Array v;
    v.a[0] = x;
    v.a[1] = x + 1;
    __builtin_add_overflow(x, 2UL, v.a);
    return 10 * v.a[0] + v.a[1];
}

__attribute__((noinline))
U truth_index(U x) {
    U v[2];
    v[0] = x; v[1] = x + 1;
    v[(_Bool)2] = x + 3;
    return 10 * v[0] + v[1];
}

__attribute__((noinline))
void report(Error *dst, const char *s, U n, const char **end) {
    Error e;
    if (!s) return;
    e.p = s;
    e.pos = 0;
    if (n < 7) e.pos = n;
    else if (n != 9) e.pos = 6;
    if (end) *end = e.p + e.pos;
    *dst = e;
}

extern U change(U);
extern void opaque(void);
/* One non-entry version stays live through a call and a merge. The other
 * field is genuinely mutable and still belongs to the ordinary slot path. */
__attribute__((noinline))
void nonentry(Pair *dst, U x, U route) {
    if (!route) return;
    Pair v;
    v.a = change(x);
    v.b = x + 7;
    if (route > 2) v.b ^= 3;
    opaque();
    *dst = v;
}
/* The later update depends on the previous dynamic value. Even though a
 * lot of iterations can skip the update, keep the mutable version. */
__attribute__((noinline))
void loop_versions(Pair *dst, U x, U route) {
    if (!route) return;
    Pair v;
    v.a = change(x);
    v.b = 0;
    for (U j = 0; j < route; ++j) {
        if ((x + j) & 1) v.a ^= change(j);
        v.b += v.a;
    }
    *dst = v;
}

/* Raw copies of exactly one initialized private word, to unaligned and
 * different external addresses. Incoming record bytes precede the updates. */
__attribute__((noinline))
void partial_words(unsigned char *dst, const Pair *src, U which) {
    Pair in = *src;
    in.b ^= which;
    if (which & 1) in.a += in.b;
    memcpy(dst + 1, &in.b, 8);
    memcpy(dst + 9, &in.a, 8);
}

static volatile U tick;
__attribute__((noinline)) U change(U x) { return x * 71 + ++tick; }
__attribute__((noinline)) void opaque(void) { ++tick; }

#include <stdio.h>
int main(void) {
    const char *s = "abcdefg";
    for (U i = 0; i < 16; ++i) {
        Pair p;
        Array a;
        Error e;
        const char *end = s;
        snapshot(&p, i);
        indices(&a, i);
        report(&e, s, i, i & 1 ? &end : 0);
        Pair n = {i, i + 1}, l = {i + 2, i + 3};
        nonentry(&n, i, (i + 1) & 7);
        loop_versions(&l, i, (i + 1) & 7);
        printf("%lu %lu %lu %lu\n", n.a, n.b, l.a, l.b);
        printf("%lu %lu %lu %lu\n", a.a[0], a.a[1], checked(i), truth_index(i));
        printf("%lu %lu %d %lu %ld\n", p.a, p.b, e.p == s, e.pos, end - s);
    }
    U seed = 0x844c5f0059fd43e5UL;
    for (U j = 0; j < 1024; ++j) {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        U route = (seed >> 3) & 15;
        Pair n = {seed, 2 * seed}, l = {3 * seed, 4 * seed};
        nonentry(&n, seed, route);
        loop_versions(&l, seed, route);
        unsigned char bytes[18] = {0};
        partial_words(bytes, &n, seed);
        U a, b;
        memcpy(&a, bytes + 1, 8); memcpy(&b, bytes + 9, 8);
        printf("%lu %lu %lu %lu %lu %lu %u %u\n", n.a, n.b, l.a, l.b, a, b,
               (unsigned)bytes[0], (unsigned)bytes[17]);
    }
}
"""

# Every function here must keep its original object code. The uninitialized
# branch is compile-only, to check that the pass cannot invent a missing store.
NEGATIVE = r"""
extern void mutate(U *);
extern void consume(Pair);
extern U *published;
void words_escaping(unsigned char *dst, Pair v) {
    mutate(&v.a);
    memcpy(dst, &v.b, 8);
}
void words_intersect(unsigned char *dst, Pair v) {
    v.a += 3;
    memcpy(dst, (const unsigned char*)&v + 4, 8);
}
void words_variable(unsigned char *dst, Pair v, U n) {
    v.a += 1;
    memcpy(dst, (const unsigned char*)&v + (n & 7), 8);
}

void escape(Pair *dst, U x) {
    Pair v;
    v.a = x; v.b = x + 1; mutate(&v.b); *dst = v;
}
void publish(Pair *dst, U x) {
    Pair v;
    v.a = x; v.b = x + 1; published = &v.a; *dst = v;
}
void by_value(Pair *dst, U x) {
    Pair v;
    v.a = x; v.b = x + 1; consume(v); *dst = v;
}
Pair returned(Pair *dst, U x) {
    Pair v;
    v.a = x; v.b = x + 1; *dst = v; return v;
}
void missing(Pair *dst, U x) {
    Pair v;
    v.a = x; if (x) v.b = x + 1; *dst = v;
}
void cyclic_copies(Pair *dst, U x) {
    Pair a, b;
    a.a=x; a.b=x+1; b=a; b.a+=3; a=b; *dst=a;
}
void overlap(Pair *dst, U x) {
    Pair v;
    v.a = x; v.b = x + 1; ((unsigned char *)&v)[3] = 9; *dst = v;
}
typedef struct { U a; unsigned b; } Padded;
void padding(Padded *dst, U x) {
    Padded v;
    v.a = x; v.b = x + 1; *dst = v;
}
void indexed(Array *dst, U x) {
    Array v;
    v.a[0] = x; v.a[1] = x + 1; v.a[x & 1]++; *dst = v;
}
void decay(Array *dst, U x) {
    Array v;
    v.a[0] = x; v.a[1] = x + 1; mutate(v.a); *dst = v;
}
void compare(Array *dst, U **shared, U **expected, U x) {
    Array v;
    v.a[0] = x; v.a[1] = x + 1;
    __atomic_compare_exchange_n(shared, expected, v.a, 0, 5, 5);
    *dst = v;
}
void overflow(Array *dst, U x) {
    Array v;
    v.a[0] = x; v.a[1] = x + 1;
    __builtin_add_overflow(x, 2UL, v.a);
    *dst = v;
}
typedef struct { volatile U a; U b; } Vol;
void vol(Vol *dst, U x) {
    Vol v;
    v.a = x; v.b = x + 1; *dst = v;
}
typedef struct { _Atomic(U) a; U b; } Atom;
void atom(Atom *dst, U x) {
    Atom v;
    v.a = x; v.b = x + 1; *dst = v;
}
"""


# Fully covered integer partitions: repeated outputs, copy-in/out, and
# acyclic private copy chains. Distinct destinations can alias each other
# or the incoming record; the original observation order must be preserved.
FULL_COPIES = r"""
typedef struct { U a,b,c,d; } Quad;
typedef struct { U a; unsigned b,c; U d; } Mixed;
typedef struct { _Alignas(8) unsigned a; unsigned b,c,d,e,f,g,h; } Eight;
typedef struct { U a; unsigned b; unsigned short c; unsigned char d,e; } Narrow;
__attribute__((noinline))
void wide_out(Eight *dst, U x, U route) {
    Eight v;
    v.a=x; v.b=x>>1; v.c=x>>2; v.d=x>>3;
    v.e=x>>4; v.f=x>>5; v.g=x>>6; v.h=x>>7;
    if (route&1) v.h+=v.a;
    *dst=v;
    if (route&2) v.a^=v.d;
    dst[1]=v;
}
__attribute__((noinline))
void narrow_out(Narrow *dst, const Narrow *src, U route) {
    Narrow v=*src;
    v.a+=route; v.b^=(unsigned)route;
    v.c+=(unsigned short)route; v.d^=(unsigned char)route; v.e+=v.d;
    *dst=v;
    if (route&1) v.c^=v.e;
    dst[1]=v;
}
__attribute__((noinline))
void twice(Pair *dst, U x) {
    Pair v;
    v.a = x; v.b = x + 1; dst[0] = v; dst[1] = v;
}
__attribute__((noinline))
void from_memory(Pair *dst, const Pair *src) {
    Pair v = *src;
    v.a++; v.b++; *dst = v;
}
__attribute__((noinline))
void copy_chain(Quad *dst, Quad *mirror, U x, U route) {
    Quad a; a.a=x; a.b=x+1; a.c=x+2; a.d=x+3;
    Quad b=a;
    if (route&1) b.b ^= x;
    b.d += route;
    Quad c=b; c.c += c.a;
    *mirror=b;
    *dst=c;
}
__attribute__((noinline))
void mixed_out(Mixed *dst, Mixed *mirror, const Mixed *src, U route) {
    Mixed v=*src;
    v.a += route; v.b ^= (unsigned)route;
    v.c += v.b; v.d ^= v.a;
    *dst=v;
    if (route&1) v.d += v.c;
    *mirror=v;
}
#include <stdio.h>
int main(void) {
    U seed=0x9e3779b97f4a7c15UL;
    for (U j=0;j<4096;j++) {
        seed ^= seed<<13; seed ^= seed>>7; seed ^= seed<<17;
        Pair p[2]; twice(p,seed); from_memory(p+(j&1),p);
        Quad q[2]; copy_chain(q,q+(j&1),seed,j);
        Mixed m[2]={{seed,(unsigned)seed,(unsigned)(seed>>32),j},{0}};
        mixed_out(m,m+(j&1),m,j);
        Eight w[2]; wide_out(w,seed,j);
        Narrow n[2]={{seed,(unsigned)(seed>>32),(unsigned short)seed,(unsigned char)j,(unsigned char)seed},{0}};
        narrow_out(n,n,j);
        for (unsigned k=0;k<2;k++) {
            printf("%u %u %u %u %u %u %u %u %lu %u %u %u %u\n",
                w[k].a,w[k].b,w[k].c,w[k].d,w[k].e,w[k].f,w[k].g,w[k].h,
                n[k].a,n[k].b,(unsigned)n[k].c,(unsigned)n[k].d,(unsigned)n[k].e);
        }
        printf("%lu %lu %lu %lu %lu %lu %lu %lu %lu %u %u %lu\n",
            p[0].a,p[0].b,p[1].a,p[1].b,q[0].a,q[0].b,q[0].c,q[0].d,
            m[0].a,m[0].b,m[0].c,m[0].d);
        if(j&1) printf("%lu %lu %lu %lu %lu %u %u %lu\n",
            q[1].a,q[1].b,q[1].c,q[1].d,m[1].a,m[1].b,m[1].c,m[1].d);
    }
}
"""


def main(aircc, host):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src, obj, app = (root / name for name in ("cases.c", "cases.o", "app"))

        def compile_obj(*args):
            sp.run([aircc, *args, "-c", src, "-o", obj], check=True)
            return obj.read_bytes()

        def run(cc, *args):
            sp.run([cc, *args, "-o", app], check=True)
            return sp.check_output([app])

        def accesses(name):
            asm = sp.check_output(["objdump", "-d", "--no-show-raw-insn",
                                   "--disassemble=" + name, obj], text=True)
            assert f"<{name}>:" in asm
            return sum("(" in line and not re.search(r"\b(lea|nop)", line)
                       for line in asm.splitlines() if "\t" in line)

        src.write_text(HEADER + POSITIVE)
        for tier in ("-O0", "-O2", "-O3"):
            ref = run(host, tier, src)
            default = compile_obj(tier)
            base = compile_obj(tier, OFF)
            assert compile_obj(tier, ON, OFF) == base
            names = ("snapshot", "indices", "report")
            if tier == "-O3": names += ("partial_words",)
            before = {name: accesses(name) for name in names}
            assert run(aircc, obj) == ref
            enabled = compile_obj(tier, ON)
            assert compile_obj(tier, OFF, ON) == enabled
            assert default == (enabled if tier == "-O3" else base)
            assert run(aircc, obj) == ref
            if tier == "-O0":
                assert base == enabled
            else:
                for name, count in before.items():
                    assert accesses(name) < count, (tier, name)
                assert compile_obj(tier, "-g", ON) == compile_obj(tier, "-g", OFF)
                no_scope = "--no-air-c-scoped-mem2reg"
                assert compile_obj(tier, no_scope, ON) == compile_obj(tier, no_scope, OFF)

        src.write_text(HEADER + POSITIVE.split("#include", 1)[0])
        for args in (("-O3", ON), ("-O2", ON), ("-O3", OFF)):
            asm = sp.check_output([aircc, *args, "-fverbose-asm", "-S", src, "-o", "-"],
                                  text=True)
            assert ("AIR SROA SSA nonentry: immutable=1" in asm) == (args == ("-O3", ON)), args
            assert "AIR SROA SSA loop_versions" not in asm, args
        for flags in (("-O1",), ("-O3", "-fasynchronous-unwind-tables"),
                      ("-O3", "-ffreestanding", "--target=aarch64-linux-gnu")):
            assert compile_obj(*flags, ON) == compile_obj(*flags, OFF), flags

        src.write_text(HEADER + NEGATIVE)
        for tier in ("-O2", "-O3"):
            assert compile_obj(tier, ON) == compile_obj(tier, OFF), tier

        src.write_text(HEADER + FULL_COPIES)
        ref = run(host, "-O3", src)
        assert compile_obj("-O2", ON) == compile_obj("-O2", OFF)
        old = compile_obj("-O3", OFF)
        names = ("twice", "from_memory", "copy_chain", "mixed_out")
        before = {name: accesses(name) for name in names}
        # Too many scalar lanes or sub-word normalization can cost more
        # than the original packed copy; both shapes remain in memory.
        cost_veto = {name: accesses(name) for name in ("wide_out", "narrow_out")}
        assert run(aircc, obj) == ref
        enabled = compile_obj("-O3", ON)
        assert enabled != old
        assert compile_obj("-O3-aggressive") == compile_obj("-O3-aggressive", ON)
        assert compile_obj("-O3", "--air-schedule=fast") == compile_obj("-O3", "--air-schedule=fast", OFF)
        assert compile_obj("-O3") == enabled
        for name, count in before.items():
            assert accesses(name) < count, name
        assert {name: accesses(name) for name in cost_veto} == cost_veto
        assert run(aircc, obj) == ref


if __name__ == "__main__":
    main(*sys.argv[1:])
