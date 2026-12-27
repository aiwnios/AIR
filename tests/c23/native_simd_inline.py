"""Private aggregate inlining and register SIMD lowering on native x86-64."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

UNIT = r"""
#include <immintrin.h>
typedef struct { float x, y; } Pair;
static Pair add(Pair a, Pair b) {
    return (Pair){a.x + b.x, a.y + b.y};
}
static Pair adjust(Pair a, Pair *original, int branch) {
    original->x = 99;
    if (branch) {
        a.y += 7;
        return a;
    }
    return (Pair){.y = a.x};
}
void pairs(Pair *p, Pair *out, int branch) {
    Pair v = adjust(*p, p, branch);
    *out = add(v, (Pair){1,2});
}
typedef struct { __m128 x, y; } VPair;

/* Partial copies and operand order matter: h.lo consumes each high half,
 * h.hi reads the same input twice. The return intentionally swaps halves.
 * The sibling with a volatile store must not be reduced to pure arithmetic. */
static volatile unsigned observed;
static VPair packed_reverse(VPair a, VPair b) {
    VPair h, r;
    h.x = _mm_sub_ps(b.y,a.y);
    h.y = _mm_add_ps(a.x,a.x);
    r.y=h.x; r.x=h.y;
    return r;
}
static VPair packed_observe(VPair a, VPair b) {
    VPair r; observed++;
    r.x=_mm_sub_ps(a.x,b.y); r.y=_mm_add_ps(b.x,a.y);
    return r;
}
unsigned packed_wrapper(float *out,const float *a,const float *b,unsigned obs) {
    VPair x={_mm_loadu_ps(a),_mm_loadu_ps(a+4)};
    VPair y={_mm_loadu_ps(b),_mm_loadu_ps(b+4)};
    VPair r=obs?packed_observe(x,y):packed_reverse(x,y);
    _mm_storeu_ps(out,r.x);_mm_storeu_ps(out+4,r.y);
    return observed;
}

void vec_fields(float *out, const float *p, int n) {
    VPair a = {_mm_loadu_ps(p), _mm_loadu_ps(p+4)};
    VPair b = {};
    for (int i=0; i<n; ++i) {
        b.x = _mm_add_ps(a.x, b.x);
        a.y = (i & 1) ? a.y : _mm_add_ps(a.y, b.x);
    }
    b.y = a.y;
    _mm_storeu_ps(out,b.x);
    _mm_storeu_ps(out+4,b.y);
}
typedef struct { long v[20]; } Big;
__attribute__((noinline)) Big build(long k) {
    Big b;
    for (int i=0; i<20; ++i) b.v[i]=k+i;
    return b;
}
Big wrap(long k) { return build(k); }
typedef struct { double a,b; } Row;
typedef struct { Row rows[6]; int n; } Table;
Table rows(int n) {
    Table t={};
    for(int j=0;j<n;++j) {
        Row *row=&t.rows[t.n++];
        row->a=1+j;
        row->b=2*j;
    }
    return t;
}
__attribute__((noinline)) Big replace(const Big *old) {
    Big b;
    b.v[0]=42;
    for (int i=1; i<20; ++i) b.v[i]=old->v[0]+i;
    return b;
}
static Big *published;
static __attribute__((noinline)) Big load_old(void) {
    Big b;
    b.v[0]=42;
    for(int i=1;i<20;i++) b.v[i]=published->v[0]+i;
    return b;
}
long escaped(long k) {
    Big b=build(k);
    published=&b;
    b=load_old();
    published=0;
    return b.v[19];
}
long alias(long k) {
    Big b=build(k);
    b=replace(&b);
    return b.v[19];
}
float min_choice(float a, float b) { return a < b ? a : b; }
double max_choice(double a, double b) { return a > b ? a : b; }
float rev_choice(float a, float b) { return a < b ? b : a; }
float reduce(const float *a,int n) {
    float x=a[0];
    for(int i=1;i<n;i++) {
        float t=a[i];
        if (t<x) x=t;
    }
    return x;
}
extern void clobber(void);
float across(float x, float y, int n) {
    float a=x, b=y;
    for(int i=0;i<n;++i) {
        a+=b;
        if(i&1) clobber();
        b-=1;
    }
    return a+b;
}
static __m128 square(__m128 x) { return _mm_mul_ps(x,x); }
void narrow(float *out, const float *p) {
    __m128 x = _mm_loadu_ps(p);
    _mm_storeu_ps(out, _mm_add_ps(square(x), _mm_set1_ps(3)));
}
#ifdef __AVX2__
static __m256 reorder(__m256 a, __m256 b) {
    __m256 lo = _mm256_unpacklo_ps(a,b), hi = _mm256_unpackhi_ps(a,b);
    return _mm256_permute2f128_ps(lo,hi,0x21);
}
void wide(float *out, const float *a, const float *b, int n) {
    __m256 x = _mm256_loadu_ps(a), y = _mm256_loadu_ps(b);
    __m256 r = reorder(x,y);
    for (int i=0; i<n; i++) {
        __m256 m = _mm256_cmp_ps(r,y,_CMP_LT_OQ);
        r = _mm256_blendv_ps(r, _mm256_add_ps(r,x), m);
    }
    _mm256_storeu_ps(out,r);
}
static __attribute__((noinline)) void write_all(float *p, __m256 x) {
    _mm256_storeu_ps(p,x);
}
float upper(float *p, const float *q) {
    float before = p[7];
    write_all(p,_mm256_loadu_ps(q));
    return p[7] - before;
}
void ties(float *out, const float *p) {
    __m256 x = _mm256_loadu_ps(p);
    _mm256_storeu_ps(out, _mm256_min_ps(_mm256_setzero_ps(),x));
    _mm256_storeu_ps(out+8, _mm256_max_ps(_mm256_setzero_ps(),x));
}
#endif
"""
MAIN = r"""
#include <stdint.h>
#include <string.h>
typedef struct { float x, y; } Pair;
void pairs(Pair*,Pair*,int);
void narrow(float*,const float*);
void wide(float*,const float*,const float*,int);
void ties(float*,const float*);
float upper(float*,const float*);
typedef struct { long v[20]; } Big;
Big wrap(long);
long alias(long), escaped(long);
typedef struct { double a,b; } Row;
typedef struct { Row rows[6]; int n; } Table;
Table rows(int);
void vec_fields(float *,const float *,int);
float min_choice(float,float), rev_choice(float,float), reduce(const float *,int);
double max_choice(double,double);
float across(float,float,int);
void clobber(void) {
    __asm__ volatile ("pxor %%xmm8,%%xmm8\n\tpxor %%xmm9,%%xmm9\n\t"
                      "pxor %%xmm10,%%xmm10\n\tpxor %%xmm11,%%xmm11\n\t"
                      "pxor %%xmm12,%%xmm12\n\tpxor %%xmm13,%%xmm13"
                      ::: "xmm8","xmm9","xmm10","xmm11","xmm12","xmm13");
}
int main(void) {
    if (across(3,8,4)!=33 || alias(5)!=24) return 6;
    if (escaped(11)!=30) return 10;
    Table t=rows(4);
    if(t.n!=4) return 11;
    for(int i=0;i<6;i++) if(t.rows[i].a!=(i<4?i+1:0) ||
                            t.rows[i].b!=(i<4?2*i:0)) return 12;
    Big big=wrap(7);
    for(int j=0;j<20;j++) if(big.v[j]!=7+j) return 7;
    uint32_t f[]={0,0x80000000,0x7fc00123,0xff800123,0x7f800000,0xff800000,0x40400000};
    uint64_t d[]={0,0x8000000000000000ULL,0x7ff8000000000123ULL,0xfff0000000000123ULL,
                  0x7ff0000000000000ULL,0xfff0000000000000ULL,0x4008000000000000ULL};
    /* A quiet comparison must not signal invalid for a quiet NaN. */
    unsigned old, clear, flags;
    __asm__ volatile ("stmxcsr %0" : "=m"(old));
    clear=old & ~63u;
    for(int i=2;i<=3;i++) {
        float a;
        memcpy(&a,f+i,4);
        __asm__ volatile ("ldmxcsr %0" :: "m"(clear));
        volatile float result=min_choice(a,1);
        __asm__ volatile ("stmxcsr %0" : "=m"(flags));
        if((flags&1)!=(i==3) || result!=1) return 13;
    }
    __asm__ volatile ("ldmxcsr %0" :: "m"(old));
    for(int i=0;i<7;i++) for(int j=0;j<7;j++) {
        float a,b; double x,y;
        memcpy(&a,f+i,4); memcpy(&b,f+j,4);
        memcpy(&x,d+i,8); memcpy(&y,d+j,8);
        float lo=min_choice(a,b), rev=rev_choice(a,b), arr[]={b,a}, r=reduce(arr,2);
        double hi=max_choice(x,y);
        if(memcmp(&lo,f+(a<b?i:j),4) || memcmp(&rev,f+(a<b?j:i),4) ||
           memcmp(&hi,d+(x>y?i:j),8) || memcmp(&lo,&r,4)) return 8;
    }
    extern unsigned packed_wrapper(float *,const float *,const float *,unsigned);
    unsigned observed=0;
    for (int n=0;n<64;n++) {
        float a[8],b[8],out[10];
        for (int j=0;j<8;j++){a[j]=(j*7+n)%19-8;b[j]=(n*11+j)%29-12;}
        out[0]=201;out[9]=-202;
        if(packed_wrapper(out+1,a,b,n&1)!=(observed+=(n&1)) || out[0]!=201 || out[9]!=-202) return 14;
        for(int j=0;j<4;j++) if(out[1+j]!=(n&1?a[j]-b[4+j]:a[j]+a[j]) ||
                                  out[5+j]!=(n&1?b[j]+a[4+j]:b[4+j]-a[4+j])) return 15;
    }
    for (int i=0;i<2;++i) {
        Pair p={4,5}, r;
        pairs(&p,&r,i);
        if (p.x!=99 || p.y!=5 || r.x!=(i?5:1) || r.y!=(i?14:6)) return 1;
    }
    _Alignas(32) float src[9]={0,1,2,3,4,5,6,7,8}, dst[17];
    float *out=dst+1, *a=src+1;
    for(int n=0;n<6;n++) {
        vec_fields(out,a,n);
        for(int i=0;i<4;i++) {
            float y=a[i+4];
            for(int j=1;j<=n;j+=2) y+=j*a[i];
            if(out[i]!=n*a[i] || out[i+4]!=y) return 9;
        }
    }
    narrow(out,a);
    for(int i=0;i<4;i++) if(out[i]!=a[i]*a[i]+3) return 2;
#ifdef RUN_WIDE
    float b[8]={8,7,6,5,4,3,2,1};
    for (int n=0;n<5;n++) {
        float ref[8]={5,4,6,3,3,6,4,5};
        wide(out,a,b,n);
        for(int i=0;i<8;i++) {
            for(int j=0;j<n;j++) if(ref[i]<b[i]) ref[i]+=a[i];
            if(out[i]!=ref[i]) return 3;
        }
    }
    out[7] = 3;
    if (upper(out,a)!=5 || out[7]!=8) return 5;
    uint32_t bits[8]={0,0x80000000,0x7fc00123,0xffc00123};
    memcpy(a,bits,32);
    ties(out,a);
    if(memcmp(out,bits,32) || memcmp(out+8,bits,32)) return 4;
#endif
    return 0;
}
"""

def main():
    if platform.machine() not in ("x86_64", "AMD64") or sys.platform != "linux":
        return 0
    air, cc = str(Path(sys.argv[1]).resolve()), sys.argv[2]
    avx2 = "avx2" in Path("/proc/cpuinfo").read_text().split()
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "unit.c").write_text(UNIT)
        (d / "main.c").write_text(MAIN)
        for isa in ("-mno-avx", "-mavx2"):
            for extra in ([], ["-fconserve-stack"]):
                sp.run([air, "-O2", isa, *extra, "-c", "unit.c"], cwd=d, check=True)
                for fn in ("narrow", "wide") if isa == "-mavx2" else ("narrow",):
                    asm = sp.check_output(["objdump", "-d", "--disassemble="+fn, "unit.o"],
                                          cwd=d, text=True)
                    assert not re.search(r"\bcallq?\b", asm), asm
                    assert ("mulps" if fn == "narrow" else "vblendvps") in asm, asm
                if isa == "-mavx2" and not extra:
                    asm = sp.check_output(["objdump", "-d", "--disassemble=min_choice", "unit.o"],
                                          cwd=d, text=True)
                    assert "vblendvps" in asm, asm
                if isa == "-mavx2" and not avx2:
                    continue
                flags = ["-DRUN_WIDE"] if isa == "-mavx2" else []
                sp.run([cc, *flags, "main.c", "unit.o", "-o", "check"], cwd=d, check=True)
                sp.run([d / "check"], check=True)
        for bad in ("__builtin_air_vec_splat(32, 1.0f)",
                    "__builtin_air_vec_load(0, 32, p)"):
            (d / "bad.c").write_text("void f(float *p) { (void)" + bad + "; }\n")
            result = sp.run([air, "-mavx", "-mno-avx2", "-c", "bad.c"], cwd=d, capture_output=True)
            assert result.returncode > 0 and b"__builtin_air_vec" in result.stderr, result

if __name__ == "__main__":
    sys.exit(main())
