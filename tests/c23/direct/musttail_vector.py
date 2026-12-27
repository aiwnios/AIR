"""Vectorize an ordinary C loop inside both mandatory tail conventions."""
from pathlib import Path
import os,platform,re,shutil,subprocess as sp,sys,tempfile
if platform.machine().lower() not in ("x86_64","amd64"):sys.exit(77)
cc=os.path.abspath(sys.argv[1]);host=shutil.which("gcc")
if not host or sp.run([host,"-E","-P","-xc","-"],input="__has_attribute(preserve_none)\n",text=True,capture_output=True).stdout.strip()!="1":sys.exit(77)
kernel='#define PN __attribute__((preserve_none))\nextern unsigned finish(const unsigned *, unsigned long, unsigned);\nextern unsigned PN finish_pn(const unsigned *, unsigned long, unsigned);\nunsigned run(const unsigned *p,unsigned long n,unsigned seed){unsigned x=seed;for(unsigned long i=0;i<n;++i)x+=p[i]; __attribute__((musttail)) return finish(p,n,x);}\nunsigned PN run_pn(const unsigned *p,unsigned long n,unsigned seed){unsigned x=seed;for(unsigned long i=0;i<n;++i)x+=p[i]; __attribute__((musttail)) return finish_pn(p,n,x);}\n'
harness='#define PN __attribute__((preserve_none))\nunsigned run(const unsigned*,unsigned long,unsigned); unsigned PN run_pn(const unsigned*,unsigned long,unsigned);\nunsigned finish(const unsigned*p,unsigned long n,unsigned x){return x ^ (unsigned)n ^ (n?p[0]:0);}\nunsigned PN finish_pn(const unsigned*p,unsigned long n,unsigned x){return finish(p,n,x);}\nunsigned a[4120];\nint main(void){for(unsigned i=0;i<4120;i++)a[i]=i*3735928559u; unsigned lens[]={0,1,3,4,7,8,15,16,17,31,32,33,127,128,129,4096}; for(unsigned o=0;o<8;o++)for(unsigned j=0;j<16;j++)for(unsigned k=0;k<8;k++){unsigned n=lens[j], s=k*0x87654321u,x=s; for(unsigned i=0;i<n;i++)x+=a[o+i];unsigned w=finish(a+o,n,x);if(run(a+o,n,s)!=w)return 1;if(run_pn(a+o,n,s)!=w)return 2;}return 0;}\n'
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp);Path("kernel.c").write_text(kernel);Path("host.c").write_text(harness)
    has_avx=Path("/proc/cpuinfo").exists() and "avx2" in Path("/proc/cpuinfo").read_text().split()
    for label,flags,vf in (("sse",["-msse2","-mno-avx"],4),("avx",["-mavx2"],8),("scalar",["--no-air-loop-vectorize"],0)):
        result=sp.run([cc,"-O3",*flags,"-fno-slp-vectorize","--no-air-loop-idioms","-c","kernel.c","-o","kernel.o"],env=dict(os.environ,AIR_CV_TRACE="1"),check=True,capture_output=True,text=True)
        widths=re.findall(r"AIR_CV_VEC shape=reduce vf=(\d+)",result.stderr)
        assert sorted(widths)==([str(vf)]*2 if vf else []),(label,widths)
        for f in ("run","run_pn"):
            d=sp.check_output(["objdump","-dr","--disassemble="+f,"kernel.o"],text=True)
            assert re.search(r"\bjmpq?\s",d) and not re.search(r"\bcallq?\s",d),(label,f,d)
            assert bool(re.search(r"\bv?paddd\s",d))==bool(vf),(label,f)
        if label!="avx" or has_avx:
            sp.run([host,"-O0","host.c","kernel.o","-o","oracle"],check=True)
            sp.run(["./oracle"],check=True)
print("SSE2/AVX2 and scalar reductions retain mandatory transfers and satisfy GCC-host boundary oracles")
