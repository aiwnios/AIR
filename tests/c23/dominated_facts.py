"""Differential checks through the native driver and a separate host caller."""
import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

CASES = r"""
typedef unsigned long W;
typedef struct { W pos, end; const unsigned char *data; } Range;

#ifndef NEGATIVE_ONLY
W scan(Range *r, unsigned limit) {
    if (!r || !r->data) return 7;
    if (!r || r->pos >= r->end) return 9;
    while (r && r->pos < r->end && r->data[r->pos] < limit) ++r->pos;
    if (r->pos == r->end) --r->pos;
    return r->pos;
}
W advance(Range *r, W stop) {
    if (r->pos >= r->end) return r->pos;
    while (r->pos < r->end) {
        ++r->pos;
        if (r->pos == stop) return r->end;
        if (r->pos & 2) ++r->pos;
    }
    return r->pos == r->end;
}
#endif

W alias(Range *r, W *q) {
    if (r->pos >= r->end) return 0;
    while (r->pos < r->end) { ++r->pos; *q = 0; }
    return r->end;
}
W partial(Range *r) {
    if (!r->end) return 0;
    for (int i=0; i<3 && r->end; i++) ((unsigned char *)&r->end)[0] >>= 1;
    return r->end;
}
W external(Range *r, void (*callback)(Range *)) {
    if (!r->end) return 0;
    while (r->pos < r->end) { ++r->pos; callback(r); }
    return r->end;
}
W changed(Range *r, Range *other) {
    if (!r || !r->end) return 8;
    if (r->pos & 1) r=other;
    return r ? r->end : 5;
}
W narrowed_truth(W x) {
    if (!x) return 7;
    if ((unsigned)x) return 11;
    return 13;
}
W unequal(W x, W y) {
    if (!x || !y) return 3;
    if (x==17) return 8;
    if (x!=y) return 9;
    return x;
}
W observe(volatile Range *r) {
    if (!r->end) return 0;
    while (r->pos < r->end) ++r->pos;
    return r->end;
}
W atomic_word(Range *r) {
    if (!r->end) return 0;
    while (r->pos < r->end) __atomic_store_n(&r->end,0,__ATOMIC_RELEASE);
    return r->end;
}
"""

CALLER = r"""
#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
typedef unsigned long W;
typedef struct { W pos, end; const unsigned char *data; } Range;
W scan(Range *,unsigned);
W advance(Range *,W);
W alias(Range *,W *);
W partial(Range *);
W external(Range *,void (*)(Range *));
W changed(Range *,Range *);
W unequal(W,W);
W narrowed_truth(W);
W observe(volatile Range *);
W atomic_word(Range *);
static W state=0xefd2351aUL, sum;
static W next(void) { state=state*6364136223846793005UL+1; return state>>32; }
static void visit(Range *r) { r->end=r->pos; }
static void check(W result, Range *r) {
    sum=(sum*131+result)*67+r->pos*31+r->end;
}
int main(void) {
    if (narrowed_truth(0)!=7 || narrowed_truth(1)!=11 ||
        narrowed_truth(1UL<<32)!=13 || narrowed_truth((1UL<<32)+1)!=11) return 5;
    long page=sysconf(_SC_PAGESIZE);
    unsigned char *p=mmap(0,page*2,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (p==MAP_FAILED || mprotect(p+page,page,PROT_NONE)) return 2;
    if (scan(NULL,1)!=7) return 3;
    Range empty={0,0,p+page};
    if (scan(&empty,1)!=9) return 4;
    for (unsigned i=0;i<30000;i++) {
        W n=next()%64, start=next()%68;
        unsigned char *a=p+page-n;
        for (W j=0;j<n;j++) a[j]=(unsigned char)next();
        Range orig={start,n,i%13 ? a : NULL}, r=orig;
        check(scan(&r,next()%258),&r);
        r=orig; check(advance(&r,next()%68),&r);
        r=orig; W tmp=0; check(alias(&r,i%2 ? &r.end : &tmp),&r);
        r=orig; check(partial(&r),&r);
        r=orig; check(external(&r,visit),&r);
        check(changed(&orig,i%2 ? &r : NULL),&orig);
        check(unequal(start,n),&orig);
        r=orig; check(observe(&r),&r);
        r=orig; check(atomic_word(&r),&r);
    }
    /* Character reads may alias the position or limit itself. In the first
       case an increment can change the next byte read by scan(). */
    for (W n=0;n<=sizeof(W);n++) for (W start=0;start<=n+1;start++) {
        for (unsigned limit=1;limit<=256;limit*=2) {
            Range r={start,n,NULL};
            r.data=(const unsigned char *)&r.pos;
            check(scan(&r,limit),&r);
            r=(Range){start,n,NULL};
            r.data=(const unsigned char *)&r.end;
            check(scan(&r,limit),&r);
        }
    }
    printf("%lu\n",sum);
    return 0;
}
"""


def main(cc, host):
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        src, caller, obj, exe, asm = (root / f for f in
                                      ("cases.c", "caller.c", "cases.o", "app", "cases.s"))
        src.write_text(CASES)
        caller.write_text(CALLER)

        def run(*cmd):
            return sp.check_output(cmd, timeout=30, env=dict(os.environ, AIR_ALLOC_VERIFY="1"))

        def build(*opts, tier="-O3-aggressive"):
            run(cc, tier, *opts, "-c", src, "-o", obj)
            return obj.read_bytes()

        def result():
            run(host, "-O2", caller, obj, "-o", exe)
            return run(exe)

        on, off = "--air-dominated-facts", "--no-air-dominated-facts"
        run(host, "-O2", "-c", src, "-o", obj)
        reference = result()
        base = build()
        assert result() == reference
        assert base == build(off) == build(on, off)
        assert build("-DNEGATIVE_ONLY") == build(on, "-DNEGATIVE_ONLY")
        enabled = build(on)
        assert enabled != base and result() == reference
        assert build(off, on) == enabled
        run(cc, "-O3-aggressive", on, "--air-opt-stats", "-S", src, "-o", asm)
        reports = [line for line in asm.read_text().splitlines() if "AIR dominated facts" in line]
        assert any(" scan:" in line and "fields=2" in line and "threads=2" in line
                   for line in reports), reports
        assert all(" scan:" in line or " advance:" in line for line in reports), reports
        print(*reports, sep="\n")
        # Ordinary O3 can now request the same bounded proof explicitly.
        # Preserve default/veto equivalence and independently check the
        # runtime oracle and no-hit object parity in the ordinary tier.
        for tier, regalloc in (("-O3", ()), ("-O2", ("--air-global-regalloc",))):
            base = build(*regalloc, tier=tier)
            assert result() == reference
            assert base == build(*regalloc, off, tier=tier) == build(*regalloc, on, off, tier=tier)
            enabled = build(*regalloc, on, tier=tier)
            assert enabled != base and result() == reference
            assert build(*regalloc, off, on, tier=tier) == enabled
            assert build(*regalloc, "-DNEGATIVE_ONLY", tier=tier) == build(*regalloc, on, "-DNEGATIVE_ONLY", tier=tier)
            run(cc, tier, *regalloc, on, "--air-opt-stats", "-S", src, "-o", asm)
            reports = [line for line in asm.read_text().splitlines() if "AIR dominated facts" in line]
            assert any(" scan:" in line and "fields=2" in line for line in reports), reports
            assert all(" scan:" in line or " advance:" in line for line in reports), reports
        # O2 without explicit whole-function allocation still declines.
        assert build(tier="-O2") == build(on, tier="-O2")
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
