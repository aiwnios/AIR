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
int main(void) {
    for (int i=0;i<2;++i) {
        Pair p={4,5}, r;
        pairs(&p,&r,i);
        if (p.x!=99 || p.y!=5 || r.x!=(i?5:1) || r.y!=(i?14:6)) return 1;
    }
    _Alignas(32) float src[9]={0,1,2,3,4,5,6,7,8}, dst[17];
    float *out=dst+1, *a=src+1;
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
