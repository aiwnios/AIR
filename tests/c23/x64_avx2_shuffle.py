#!/usr/bin/env python3
"""Check arbitrary byte controls, lane construction, single evaluation and ABI."""
import ctypes as ct
from pathlib import Path
import platform
import os
import random
import subprocess as sp
import sys
import tempfile

def typed_case():
    rows = ["""
#define GET(p) _mm256_loadu_si256((const __m256i_u *)(p))
#define PUT(p,x) _mm256_storeu_si256((__m256i_u *)(p),(x))
static int count_once(int n, unsigned *visits) { ++*visits; return n; }
extern void change(unsigned char *,unsigned);
static inline __m256i mix(__m256i x, __m256i y) {
  return _mm256_add_epi64(_mm256_xor_si256(x,y),x);
}
/* External bases may alias even at different input offsets; narrow/partial
   writes, a CFG edge, a rebinding of slot and an observing call all matter.
   Both copies out of held must observe the value captured before the call. */
void history(unsigned char *a,unsigned char *b,unsigned char *c,
             unsigned off,unsigned mode) {
  __m256i x=GET(a), y=GET(a+32);
  PUT(b,mix(x,y));
  unsigned char *slot=a, *p=slot;
  PUT(c,mix(GET(p),GET(b+off)));
  if (mode&1) b[off]=(unsigned char)(17+(mode&7));
  else PUT(b+off,mix(x,GET(c)));
  __m256i old=mix(GET(a),GET(c+off));
  if(mode&2)change(b,off);
  else {slot=b; p=slot;}
  __m256i held=({__m256i tmp=mix(GET(p),GET(c+off));tmp;});
  PUT(a+32,mix(old,held));PUT(b,mix(y,GET(c)));PUT(c+32,mix(held,GET(a+off)));
}
void lifetime(unsigned char *out,unsigned char *a,unsigned char *b,
              unsigned off,unsigned mode) {
  __m256i entry=mix(GET(a),GET(b)), twice=mix(entry,GET(a+32)), shared;
  __m256i escaped=twice;
  if(mode&1)shared=mix(twice,GET(b+off)); else shared=mix(entry,GET(a+off));
  __m256i before=mix(shared,entry);
  change((unsigned char *)&escaped,off);
  for(unsigned i=0;i<=mode%3;i++){
    PUT(out,mix(before,escaped));
    shared=mix(GET(a+off),shared);
    if(mode&2)change(b,off);else PUT(b+off,mix(shared,twice));
    before=mix(shared,entry);
  }
  PUT(out+32,mix(before,escaped));
}

"""]
    rows.append("extern unsigned home_rhs(unsigned*,unsigned),home_read(unsigned*,unsigned);")
    for name, setup, result in [
        ("unread","(void)home_rhs(count,x);unsigned v=0x61937c4aU;","*count"),
        ("mixed","unsigned v=home_rhs(count,x);v=0x61937c4aU;","*count"),
        ("escaped","unsigned v=home_rhs(count,x);v=0x61937c4aU;unsigned before=home_read(&v,x);","before^v"),
        ("partial","unsigned v=home_rhs(count,x);v=0x61937c4aU;((unsigned char*)&v)[x%4]^=(unsigned char)x;","v"),
        ("volatile","volatile unsigned v=home_rhs(count,x);v=0x61937c4aU;","v"),
        ("select","unsigned a=0x61937c4aU,b=home_rhs(count,x);unsigned before=home_read((x&1)?&a:&b,x);","before+a+b"),
    ]:
        rows.append(f"unsigned home_{name}(unsigned char*d,const unsigned char*in,unsigned*count,unsigned x){{"
                    f"__m256i z=GET(in),y=GET(in+32); z=mix(z,y);z=mix(z,y);z=mix(z,y);z=mix(z,y);"
                    f"{setup} PUT(d,z);return {result};}}")
    # A compound literal in the loop's controlling expression is one
    # object for this execution of the loop statement, not a new object
    # per iteration. saved may therefore alias the later zero initializer.
    for words in (4,8,16):
        rows.append(f"""
void zero_run_{words}(unsigned char*out,unsigned long long *p,
                      const unsigned long long*input,unsigned shift,unsigned repeat) {{
  unsigned i=0; unsigned long long *same,*saved;
  __m256i z=GET(input), y=GET(input+4);
  z=mix(z,y);z=mix(z,y);z=mix(z,y);z=mix(z,y);
  while ((saved=p,PUT(saved,z),same=(unsigned long long[{words}]){{0}},
          PUT(out,GET(saved)),i++<repeat)) p=same+shift;
}}
""")
    for width in (16,32,64):
        for d in ("slli","srli"):
            op = f"_mm256_{d}_epi{width}"
            rows.append(f"void {d}{width}(unsigned char *o,const unsigned char *x,int n,unsigned *visits)"
                        f"{{__m256i v=counted(x,visits);PUT(o,{op}(v,count_once(n,visits)));}}")
            for n in (0,1,width-1,width,255,256,-1):
                rows.append(f"void {d}{width}_c{n+2}(unsigned char *o,const unsigned char *x)"
                            f"{{PUT(o,{op}(GET(x),{n}));}}")
    rows.append("void perm(unsigned char *o,const unsigned char *x,unsigned i){__m256i v=GET(x); switch(i){")
    rows += [f"case {n}:PUT(o,_mm256_permute4x64_epi64(v,{n})); break;" for n in range(256)]
    return "\n".join(rows+["}}"])

def typed_checks(lib,ref):
    seed = random.Random(0xf18a3029)
    out = ct.create_string_buffer(32)
    for name in ("unread","mixed","escaped","partial","volatile","select"):
        for _ in range(24):
            data=seed.randbytes(64);x=seed.getrandbits(32);initial=seed.getrandbits(32);obs=[]
            for impl in (ref,lib):
                count=ct.c_uint(initial)
                fn=getattr(impl,"home_"+name);fn.restype=ct.c_uint
                value=fn(out,data,ct.byref(count),ct.c_uint(x))
                # Even a write never subsequently read must evaluate its RHS.
                assert count.value==((initial*17)^(x+3))%(1<<32)
                obs.append((value,count.value,out.raw))
            assert obs[0]==obs[1],name
    for words in (4,8,16):
        for shift in range(words-3):
            for repeat in (0,1,3):
                data=(ct.c_ulonglong*8)(*[seed.getrandbits(64) for _ in range(8)])
                expected=[]
                for fn in (ref,lib):
                    stored=(ct.c_ulonglong*4)()
                    getattr(fn,f"zero_run_{words}")(out,stored,data,shift,repeat)
                    expected.append((out.raw,bytes(stored)))
                assert expected[0]==expected[1] and expected[1][0]==(bytes(32) if repeat else expected[1][1]),(words,shift,repeat)
    for _ in range(5):
        src = seed.randbytes(32)
        for width in (16,32,64):
            size = width//8
            for direction in ("slli","srli"):
                for n in (-2147483648,-257,-1,0,1,7,15,16,31,32,63,64,65,127,255,256,257,2147483647):
                    visits = ct.c_uint()
                    getattr(lib,f"{direction}{width}")(out,src,n,ct.byref(visits))
                    lanes = [int.from_bytes(src[k:k+size],"little") for k in range(0,32,size)]
                    shifted = [0 if not 0<=n<width else ((v<<n)&((1<<width)-1) if direction=="slli" else v>>n) for v in lanes]
                    want = b"".join(v.to_bytes(size,"little") for v in shifted)
                    assert out.raw==want and visits.value==2,(direction,width,n)
                    if n in (0,1,width-1,width,255,256,-1):
                        getattr(lib,f"{direction}{width}_c{n+2}")(out,src)
                        assert out.raw==want,(direction,width,n,"ICE")
        for n in range(256):
            lib.perm(out,src,n)
            assert out.raw==b"".join(src[k:k+8] for j in range(4) for k in [8*((n>>(2*j))&3)])
    for i in range(2048):
        initial = seed.randbytes(196)
        actual = ct.create_string_buffer(initial,196)
        expected = ct.create_string_buffer(initial,196)
        a,b,c = [seed.randrange(48) for _ in range(3)]
        off,mode = seed.randrange(32),seed.randrange(8)
        for fn,buf in ((ref,expected),(lib,actual)):
            fn.history(ct.byref(buf,a),ct.byref(buf,b),ct.byref(buf,c),off,mode)
            fn.lifetime(ct.byref(buf,c),ct.byref(buf,a),ct.byref(buf,b),off%18,mode)
        assert expected.raw==actual.raw,(i,a,b,c,off,mode)

def check_observable_rhs(air,host,d):
    # A scalar result can be unused but its floating-point evaluation still
    # observable. Actuals come from another TU to preclude constant folding.
    (d/"fenv.c").write_text("""#pragma STDC FENV_ACCESS ON
#include <immintrin.h>
#define LD(p) _mm256_loadu_si256((const __m256i_u*)(p))
#define PAIR(z,b) z=_mm256_xor_si256(z,b);z=_mm256_add_epi64(z,b)
#define HEAD __m256i z=LD(in),b=LD(in+32);PAIR(z,b);PAIR(z,b);PAIR(z,b);PAIR(z,b)
void fp_one(unsigned char*d,const unsigned char*in,double a,double b_){
 HEAD;unsigned unused=(a*b_)>0.;_mm256_storeu_si256((__m256i_u*)d,z);}
void fp_mixed(unsigned char*d,const unsigned char*in,double a,double b_){
 HEAD;unsigned unused=(a*b_)>0.;unused=0x61937c4aU;_mm256_storeu_si256((__m256i_u*)d,z);}
""")
    (d/"fenv-check.c").write_text("""#include <fenv.h>
#include <float.h>
typedef void F(unsigned char*,const unsigned char*,double,double);
extern F fp_one,fp_mixed;
int main(void){unsigned char dst[32]={0},in[64]={0};volatile double a=DBL_MAX,b=2.;
 F*fn[2]={fp_one,fp_mixed};for(unsigned i=0;i<2;i++){feclearexcept(FE_ALL_EXCEPT);
 fn[i](dst,in,a,b);if(!fetestexcept(FE_OVERFLOW))return (int)i+1;}return 0;}
""")
    sp.run([air,"-O3","-g","-mavx2","-ftrapping-math","-ffp-contract=off",
            "-c",d/"fenv.c","-o",d/"fenv.o"],check=True)
    sp.run([host,"-O0","-frounding-math",d/"fenv-check.c",d/"fenv.o","-lm","-o",d/"fenv-check"],check=True)
    sp.run([d/"fenv-check"],check=True)

def main():
    if platform.machine() not in ("x86_64", "AMD64") or not Path("/proc/cpuinfo").exists():
        return 77
    if "avx2" not in Path("/proc/cpuinfo").read_text().split():
        return 77
    air, host = sys.argv[1:3]
    case = ['#include <immintrin.h>', """
void shuffle(unsigned char *d, const unsigned char *a, const unsigned char *b) {
  _mm256_storeu_si256((__m256i *)d, _mm256_shuffle_epi8(
      _mm256_loadu_si256((const __m256i *)a), _mm256_loadu_si256((const __m256i *)b)));
}
static int observe(int v, unsigned *counter) { ++*counter; return v; }
static __attribute__((noinline)) __m256i counted(const unsigned char *v, volatile unsigned *count) {
  ++*count; return _mm256_loadu_si256((const __m256i *)v);
}
void select_vec(unsigned char *out, unsigned char *left, const unsigned char *right,
                volatile unsigned *count, unsigned mode) {
  __m256i r;
  switch (mode) {
    case 0: r = (unsigned char)257 == 1 ? _mm256_loadu_si256((const __m256i *)left) : counted(right,count); break;
    case 1: r = (unsigned)-1 < 1u ? counted(left,count) : _mm256_loadu_si256((const __m256i *)right); break;
    case 2: r = (*count)++ ? counted(left,count) : _mm256_loadu_si256((const __m256i *)right); break;
    default: r = 1 == 1 ? counted(left,count) : ({ asm volatile("" ::: "memory"); counted(right,count); }); break;
  }
  /* A selected value is a snapshot, not a later read of left. */
  left[0] ^= 0xff;
  _mm256_storeu_si256((__m256i *)out,r);
}

"""]
    for bits, suffix, ty in [(8, "8", "char"), (16, "16", "short"), (32, "32", "int"), (64, "64x", "long long")]:
        n = 256 // bits
        for reverse, op in enumerate(("setr", "set")):
            for dynamic in (0, 1):
                args = ",".join(f"({ty})observe(s[{i}],&counter[{i}])" if dynamic else f"({ty})({11*i-67})" for i in range(n))
                case.append(f"void pack{bits}_{reverse}_{dynamic}(unsigned char *d,const int *s,unsigned *counter)"
                            f"{{_mm256_storeu_si256((__m256i*)d,_mm256_{op}_epi{suffix}({args}));}}")
    with tempfile.TemporaryDirectory(prefix="air-avx2-pack-") as temp:
        d = Path(temp)
        check_observable_rhs(air,host,d)
        (d / "case.c").write_text("\n".join(case+[typed_case()]))
        (d / "change.c").write_text("void change(unsigned char*p,unsigned n){for(unsigned i=0;i<13;i++)p[n+i]^=(unsigned char)(i*17+n);}"
                                   "unsigned home_rhs(unsigned*p,unsigned x){*p=(*p*17u)^(x+3u);return *p+919u;}"
                                   "unsigned home_read(unsigned*p,unsigned x){unsigned old=*p;*p=old+37u*x+41u;return old;}")
        mut = d / "change.o"
        sp.run([host,"-O2","-fPIC","-c",d/"change.c","-o",mut],check=True)
        sp.run([host,"-O2","-mavx2","-fPIC","-shared",d/"case.c",mut,"-o",d/"ref.so"],check=True)
        ref = ct.CDLL(str(d/"ref.so"))
        for index, opts in enumerate((["-O0"], ["-O2"], ["-O3","-g"], ["-O3-aggressive"], ["-O2", "-D__AIR_LEGACY_AVX2_SHUFFLES=1", "-D__AIR_LEGACY_AVX2_SHIFT_TRANSPORT=1"], ["-O3","-g","-DTRANSPORT_OFF_TEST=1"])):
            obj, so = d / "case.o", d / f"case{index}.so"
            env=dict(os.environ)
            if "-DTRANSPORT_OFF_TEST=1" in opts: env["AIR_C23_VECTOR_TRANSPORT"]="0"
            sp.run([air, *opts, "-mavx2", "-fPIC", "-c", d / "case.c", "-o", obj], check=True,env=env)
            sp.run([host, "-shared", obj, mut, "-o", so], check=True)
            lib, out = ct.CDLL(str(so)), ct.create_string_buffer(32)
            typed_checks(lib,ref)
            src = bytes((i * 11 + 3) & 255 for i in range(32))
            for mode in range(4):
                for initial in (0, 1):
                    left = ct.create_string_buffer(src)
                    right = bytes(x ^ 0xa5 for x in src)
                    count = ct.c_uint(initial)
                    lib.select_vec(out,left,right,ct.byref(count),mode)
                    assert out.raw == (right if mode == 1 or (mode == 2 and not initial) else src)
                    assert count.value == initial + (mode == 2) + (mode == 2 and bool(initial)) + (mode == 3)
                    assert left.raw[:32] == bytes([src[0]^255]) + src[1:]
            for j in range(256):
                mask = bytes((j + i * 29) & 255 for i in range(32))
                lib.shuffle(out, src, mask)
                assert out.raw == bytes(0 if k & 128 else src[(i & 16) + (k & 15)] for i, k in enumerate(mask))
            for bits in (8, 16, 32, 64):
                n = 256 // bits
                for reverse in (0, 1):
                    for dynamic in (0, 1):
                        for j in range(9):
                            counts = (ct.c_uint * n)()
                            inputs = (ct.c_int * n)(*((31*i + 3*j) % 197 - 99 for i in range(n)))
                            getattr(lib, f"pack{bits}_{reverse}_{dynamic}")(out, inputs, counts)
                            vals = [(inputs[i] if dynamic else 11*i-67) % (1 << bits) for i in range(n)]
                            if reverse:
                                vals.reverse()
                            assert out.raw == b"".join(v.to_bytes(bits // 8, "little") for v in vals)
                            assert list(counts) == [dynamic] * n
            if opts == ["-O2"]:
                dis = sp.check_output(["objdump", "-d", "--disassemble=shuffle", obj], text=True)
                assert "vpshufb" in dis and "call" not in dis
                unread = sp.check_output(["objdump","-d","--disassemble=home_unread",obj],text=True)
                assert "0x61937c4a" not in unread, "unobserved scalar store remains"

    return 0

if __name__ == "__main__":
    sys.exit(main())
