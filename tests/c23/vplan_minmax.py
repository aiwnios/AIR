#!/usr/bin/env python3
"""Exact counted i32 min/max: source witness, lane codegen, declines, oracle."""
import os
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path


SOURCE = r"""
void smin(int *restrict z,const int *restrict a,const int *restrict b,int n){for(int i=0;i<n;i++)z[i]=a[i]<b[i]?a[i]:b[i];}
void smax(int *restrict z,const int *restrict a,const int *restrict b,int n){for(int i=0;i<n;i++)z[i]=a[i]>=b[i]?a[i]:b[i];}
void umin(unsigned *restrict z,const unsigned *restrict a,const unsigned *restrict b,int n){for(int i=0;i<n;i++)z[i]=a[i]<=b[i]?a[i]:b[i];}
void umax(unsigned *restrict z,const unsigned *restrict a,const unsigned *restrict b,int n){for(int i=0;i<n;i++)z[i]=a[i]>b[i]?a[i]:b[i];}
void clamp(int *restrict z,const int *restrict a,int n){for(int i=0;i<n;i++)z[i]=a[i]<0?0:a[i]>255?255:a[i];}
void clamp_byte(unsigned char *restrict z,const int *restrict a,int n){for(int i=0;i<n;i++)z[i]=a[i]<0?0:a[i]>255?255:a[i];}
void aliasmax(unsigned *z,const unsigned *a,const unsigned *b,int n){for(int i=0;i<n;i++)z[i]=a[i]<b[i]?b[i]:a[i];}
int volmin(volatile int *a,volatile int *b){return *a<*b?*a:*b;}
extern int side(int);
int effectmin(int a,int b){return side(a)<side(b)?side(a):side(b);}
void mixed(unsigned *restrict z,const int *restrict a,const unsigned *restrict b,int n){for(int i=0;i<n;i++)z[i]=a[i]<b[i]?a[i]:b[i];}
void volmap(int *restrict z,volatile int *restrict a,const int *restrict b,int n){for(int i=0;i<n;i++)z[i]=a[i]<b[i]?a[i]:b[i];}
void minbound(int *restrict z,const int *restrict a,int n){for(int i=0;i<n;i++)z[i]=a[i]<255?a[i]:255;}
int explicit_loaded(const int *a,const int *b,int select){return __branchless_choice(select,*a,*b);}
int explicit_min(int a,int b){return __branchless_choice(a<b,a,b);}
static inline __attribute__((always_inline)) int paeth_helper(int a,int b,int c){
  int thresh=c*3-(a+b),lo=a<b?a:b,hi=a<b?b:a;
  int t0=(hi<=thresh)?lo:c; return (thresh<=lo)?hi:t0;
}
void paeth_rows(unsigned char *dst,const unsigned char *y,int n){
  for(int i=3;i<n;i++)dst[i]+=paeth_helper(dst[i-3],y[i],y[i-3]);
}
/* Three consumers of the predicate: do not suppress a live boolean. */
int minmax_observed(int a,int b,int *lo,int *hi){
  int less=a<b; *lo=less?a:b; *hi=less?b:a; return less;
}
"""

ORACLE = r"""
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define N 1029
void smin(int*,const int*,const int*,int);void smax(int*,const int*,const int*,int);
void umin(unsigned*,const unsigned*,const unsigned*,int);void umax(unsigned*,const unsigned*,const unsigned*,int);
void clamp(int*,const int*,int);void clamp_byte(unsigned char*,const int*,int);void aliasmax(unsigned*,const unsigned*,const unsigned*,int);
void mixed(unsigned*,const int*,const unsigned*,int);void volmap(int*,volatile int*,const int*,int);void minbound(int*,const int*,int);
int volmin(volatile int*,volatile int*);int effectmin(int,int);
int explicit_loaded(const int*,const int*,int);int explicit_min(int,int);
void paeth_rows(unsigned char*,const unsigned char*,int);
int minmax_observed(int,int,int*,int*);
static int paeth_ref(int a,int b,int c){
  int p=a+b-c,pa=abs(p-a),pb=abs(p-b),pc=abs(p-c);
  return pa<=pb&&pa<=pc?a:pb<=pc?b:c;
}
int calls;int side(int a){++calls;return a;}
static uint32_t next(uint32_t *s){*s^=*s<<13;*s^=*s>>17;*s^=*s<<5;return *s;}
int main(void){
  if(!__builtin_cpu_supports("avx2")||!__builtin_cpu_supports("sse4.1"))return 77;
  int sa[N],sb[N],z[N],ref[N];unsigned ua[N],ub[N],uz[N],uref[N];unsigned char by[N],bref[N];
  unsigned bounds[]={0,1,7,8,15,16,31,32,63,127,255,256,257,511,1024};uint32_t seed=1;
  for(int k=0;k<N;k++){ua[k]=next(&seed);ub[k]=next(&seed);memcpy(sa+k,ua+k,4);memcpy(sb+k,ub+k,4);}sa[1]=INT_MIN;sb[1]=INT_MAX;sa[2]=INT_MAX;sb[2]=INT_MIN;sa[3]=sb[3]=0;ua[3]=UINT_MAX;ub[3]=0;
  for(unsigned j=0;j<sizeof bounds/sizeof *bounds;j++){int n=bounds[j];for(int off=0;off<4;off++)for(int k=0;k<6;k++){
    memset(z,0x33,sizeof z);memset(ref,0x33,sizeof ref);memset(uz,0x44,sizeof uz);memset(uref,0x44,sizeof uref);memset(by,0x55,sizeof by);memset(bref,0x55,sizeof bref);
    for(int i=off;i<off+n;i++){ref[i]=k==0?(sa[i]<sb[i]?sa[i]:sb[i]):k==1?(sa[i]>sb[i]?sa[i]:sb[i]):sa[i]<0?0:sa[i]>255?255:sa[i];uref[i]=k==2?(ua[i]<ub[i]?ua[i]:ub[i]):ua[i]>ub[i]?ua[i]:ub[i];bref[i]=ref[i];}
    switch(k){case 0:smin(z+off,sa+off,sb+off,n);break;case 1:smax(z+off,sa+off,sb+off,n);break;case 2:umin(uz+off,ua+off,ub+off,n);break;case 3:umax(uz+off,ua+off,ub+off,n);break;case 4:clamp(z+off,sa+off,n);break;case 5:clamp_byte(by+off,sa+off,n);break;}
    if(k<2||k==4){if(memcmp(z,ref,sizeof z))return 1+k;}else if(k<4){if(memcmp(uz,uref,sizeof uz))return 1+k;}else if(memcmp(by,bref,sizeof by))return 6;
  }}
  memcpy(uz,ua,sizeof uz);memcpy(uref,ua,sizeof uref);for(int i=0;i<N-1;i++)uref[i+1]=uref[i]>ub[i]?uref[i]:ub[i];aliasmax(uz+1,uz,ub,N-1);if(memcmp(uz,uref,sizeof uz))return 70;
  volatile int a=5,b=7;if(volmin(&a,&b)!=5||effectmin(5,7)!=5||calls!=3)return 71;
  mixed(uz,sa,ub,N);for(int i=0;i<N;i++)if(uz[i]!=((unsigned)sa[i]<ub[i]?(unsigned)sa[i]:ub[i]))return 72;
  volmap(z,sa,sb,N);for(int i=0;i<N;i++)if(z[i]!=(sa[i]<sb[i]?sa[i]:sb[i]))return 73;
  minbound(z,sa,N);for(int i=0;i<N;i++)if(z[i]!=(sa[i]<255?sa[i]:255))return 74;
  int p=INT_MIN,q=INT_MAX;if(explicit_loaded(&p,&q,1)!=p||explicit_loaded(&p,&q,0)!=q||explicit_min(q,p)!=p)return 75;
  int lo,hi;if(minmax_observed(q,p,&lo,&hi)||lo!=p||hi!=q)return 76;
  /* Independent absolute-distance predictor, recurrence, tails, alignments
     and a may-alias argument (both loads must retain original order). */
  for(int n=0;n<514;n++)for(int off=0;off<4;off++)for(int alias=0;alias<2;alias++){
    unsigned char src[520],got[520],want[520];
    for(int k=0;k<520;k++){src[k]=next(&seed);got[k]=want[k]=next(&seed);}
    unsigned char *y=alias?want:src;
    for(int i=3;i<n;i++){int j=i+off;want[j]+=paeth_ref(want[j-3],y[j],y[j-3]);}
    paeth_rows(got+off,(alias?got:src)+off,n);
    if(memcmp(got,want,sizeof got))return 78;
  }
  puts("min/max oracle PASS");return 0;
}
"""


def main():
    if platform.machine() not in ("x86_64", "AMD64") or not shutil.which("objdump"):
        return 77
    aircc, hostcc = sys.argv[1:3]
    with tempfile.TemporaryDirectory(prefix="air-minmax-") as name:
        root = Path(name)
        source, oracle, obj, exe = (root / x for x in ("kernel.c", "oracle.c", "kernel.o", "check"))
        source.write_text(SOURCE)
        oracle.write_text(ORACLE)
        env = dict(os.environ)
        env.pop("AIR_EXPERIMENTAL_C_MINMAX_SELECT", None)
        env.pop("AIR_EXPERIMENTAL_C_LOCAL_MINMAX_SELECT", None)
        # Probe CPU before executing AVX2 output, independent of AIRcc.
        sp.run([hostcc, "-O2", "-c", oracle, "-o", root / "oracle.o"], check=True)
        for trial, extra, packed in (
            (False, [], False),
            (True, [], True),
            (True, ["--air-cmov"], True),
            (True, ["-mno-avx2", "-msse4.1"], True),
            (True, ["-mno-avx2", "-mno-sse4.1"], False),
            (True, ["--no-air-loop-vectorize"], False),
            (True, ["-O2"], False),
        ):
            config = dict(env)
            if trial:
                config["AIR_EXPERIMENTAL_C_MINMAX_SELECT"] = "1"
            sp.run([aircc, "-O3", "-mavx2", *extra, "-c", source, "-o", obj], env=config, check=True)
            dump = sp.check_output(["objdump", "-d", obj], text=True)
            labels = list(re.finditer(r"(?m)^[0-9a-f]+ <([a-z0-9_]+)>:$", dump))
            bodies = {v[1]: dump[v.end():labels[i+1].start() if i+1<len(labels) else len(dump)] for i,v in enumerate(labels)}
            for fn, mn in (("smin", "pminsd"), ("smax", "pmaxsd"), ("umin", "pminud"), ("umax", "pmaxud")):
                assert bool(re.search(r"\bv?" + mn + r"\b", bodies[fn])) == packed, (fn, extra, bodies[fn])
            for fn in ("mixed", "volmap", "volmin", "effectmin"):
                assert not re.search(r"\bv?p(?:min|max)[us]d\b", bodies[fn]), (fn, extra, bodies[fn])
            for fn in ("explicit_loaded", "explicit_min"):
                # Explicit intrinsic remains branchless even under the costed
                # ordinary-select policy; both input loads were requested.
                assert not re.search(r"\bj(?!mp\b)[a-z]+\b", bodies[fn]), (fn, extra, bodies[fn])
                assert "cmov" in bodies[fn], (fn, extra, bodies[fn])
            sp.run([hostcc, root / "oracle.o", obj, "-o", exe], check=True)
            rc = sp.run([exe], timeout=30).returncode
            if rc == 77:
                return 77
            assert rc == 0, (trial, extra, rc)
        local_env=dict(env, AIR_EXPERIMENTAL_C_MINMAX_SELECT="1",
                       AIR_EXPERIMENTAL_C_LOCAL_MINMAX_SELECT="1")
        for extra in ([], ["--air-cmov"], ["--no-air-loop-vectorize"],
                      ["-mno-avx2","-mno-sse4.1"]):
            sp.run([aircc,"-O3","-mavx2",*extra,"-c",source,"-o",obj],env=local_env,check=True)
            dump=sp.check_output(["objdump","-d","--disassemble=paeth_rows",obj],text=True)
            if not extra:
                # The CMOV and directly following Jcc consume the same
                # preceding comparison. No SETcc/TEST boolean trampoline.
                assert re.search(r"cmp[^\n]*\n[^\n]*mov[^\n]*\n[^\n]*cmovl[^\n]*\n[^\n]*jl\b",dump),dump
            sp.run([hostcc,root/"oracle.o",obj,"-o",exe],check=True)
            assert sp.run([exe],timeout=30).returncode==0,extra
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
