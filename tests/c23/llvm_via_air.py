#!/usr/bin/env python3
"""CIR -> AIR -> typed LLVM scalar: sole route, independent ABI peers,
both IR/bitcode formats, and fail-closed unsupported cases. No timing claims."""
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
stock = str(Path(sys.argv[2]).resolve()) if len(sys.argv) > 2 else None
clang = os.getenv("CLANG") or shutil.which("clang")
gcc = os.getenv("GCC") or shutil.which("gcc")
opt = shutil.which("opt")
if platform.system()!="Linux" or platform.machine() != "x86_64" or not clang or not gcc:
    print("SKIP: AIR LLVM scalar pilot requires Linux x86-64, GCC and Clang")
    sys.exit(77)
marker = "; CIR -> AIR -> typed AIR LLVM scalar module"
src = r"""
typedef unsigned long U;
extern signed char host_s(signed char);
extern unsigned char host_uc(unsigned char);
extern short host_ss(short);
extern unsigned short host_us(unsigned short);
extern _Bool host_b(_Bool);
extern int host_i(int);
extern unsigned host_ui(unsigned);
extern long host_l(long);
extern U host_ul(U);
extern float host_f(float);
extern double host_d(double);
extern U *host_p(U *);
extern void host_v(U *, U);
extern U external_word;

signed char a_s(signed char x){return host_s(x);}
unsigned char a_uc(unsigned char x){return host_uc(x);}
short a_ss(short x){return host_ss(x);}
unsigned short a_us(unsigned short x){return host_us(x);}
_Bool a_b(_Bool x){return host_b(x);}
int a_i(int x){return host_i(x);}
unsigned a_ui(unsigned x){return host_ui(x);}
long a_l(long x){return host_l(x);}
U a_ul(U x){return host_ul(x);}
float a_f(float x){return host_f(x);}
double a_d(double x){return host_d(x);}
U *a_p(U *x){return host_p(x);}
void a_v(U *p,U x){host_v(p,x);}
U data[4]={3,5,7,11};
const U rodata[2]={17,23};
static U private_word=19;
U *global_ref=data+2;
U *ext_ref=&external_word;
const char *message(void){return "typed AIR scalar module";}
U *private_addr(void){return &private_word;}
U *external_addr(void){return &external_word;}
U global_read(void){return data[1]+rodata[0]+*global_ref+*ext_ref;}
U (*external_function(void))(U){return host_ul;}
U (*relocated_function)(U)=host_ul;
U a_calc(U x,U count,volatile U *p){
    U a=x;
    for(U i=0;i<count;i++){
        if(i&1)a ^= i*9+5; else a += 7*i;
        *p=a;
    }
    return a+*p;
}
U many(U a,U b,U c,U d,U e,U f,U g,U h) {
    return a+3*b+5*c+7*d+11*e+13*f+17*g+19*h;
}
double many_fp(double a,double b,double c,double d,double e,double f,double g,double h,double i) {
    return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i;
}
U a_many(U x){return many(x,2,3,4,5,6,7,8);}
double a_many_fp(double x){return many_fp(x,2.,3.,4.,5.,6.,7.,8.,9.);}
"""
oracle = r"""
#include <stdio.h>
#include <string.h>
typedef unsigned long U;
signed char host_s(signed char x){return x;}
unsigned char host_uc(unsigned char x){return x;}
short host_ss(short x){return x;}
unsigned short host_us(unsigned short x){return x;}
_Bool host_b(_Bool x){return !x;}
int host_i(int x){return x;}
unsigned host_ui(unsigned x){return x^0x9abcdef0u;}
long host_l(long x){return x;}
U host_ul(U x){return x^0xfedcba9876543210UL;}
float host_f(float x){return -x;}
double host_d(double x){return -x;}
U *host_p(U *x){return x+1;}
void host_v(U *p,U x){*p=x;}
U external_word=31;
signed char a_s(signed char); unsigned char a_uc(unsigned char);
short a_ss(short); unsigned short a_us(unsigned short); _Bool a_b(_Bool);
int a_i(int); unsigned a_ui(unsigned); long a_l(long); U a_ul(U);
float a_f(float); double a_d(double); U *a_p(U *); void a_v(U*,U);
extern U data[4], *global_ref,*ext_ref; extern const U rodata[2];
U *private_addr(void), *external_addr(void);
U global_read(void);const char *message(void);
U (*external_function(void))(U); extern U (*relocated_function)(U);
U a_calc(U,U,volatile U*);
U many(U,U,U,U,U,U,U,U); U a_many(U);
double many_fp(double,double,double,double,double,double,double,double,double);
double a_many_fp(double);
int main(void){
  if(a_s(-123)!=-123 || a_uc(250)!=250 || a_ss(-31001)!=-31001 ||
     a_us(65533)!=65533 || a_b(0)!=1 || a_b(1)!=0 || a_i(-2147483647)!=-2147483647 ||
     a_ui(0x80000000u)!=(0x80000000u^0x9abcdef0u) ||
     a_l(-9223372036854775807L)!=-9223372036854775807L ||
     a_ul(~0UL)!=host_ul(~0UL)) return 1;
  if(a_f(-2.5f)!=2.5f || a_d(-17.125)!=17.125) return 2;
  U p[2]={0,0};if(a_p(p)!=p+1)return 3; a_v(p,42);if(*p!=42)return 4;
  if(global_ref!=data+2 || ext_ref!=&external_word||external_addr()!=ext_ref||
     strcmp(message(),"typed AIR scalar module")||global_read()!=60) return 5;
  U *q=private_addr();if(*q!=19)return 6;*q=37;if(private_addr()!=q||*private_addr()!=37)return 7;
  if(external_function()!=host_ul||relocated_function!=host_ul||relocated_function(7)!=host_ul(7))return 8;
  U m=many(1,2,3,4,5,6,7,8); if(m!=454||a_many(1)!=m)return 9;
  double d=many_fp(1,2,3,4,5,6,7,8,9);if(d!=285.||a_many_fp(1.)!=d)return 10;
  U digest=0,x=0xdeadbeefUL;
  for(U j=0;j<1024;j++){
    x=x*6364136223846793005UL+1;U n=j%31,a=x,word=0,expected=0;
    for(U i=0;i<n;i++){if(i&1)a^=i*9+5;else a+=7*i; expected=a;}
    U y=a_calc(x,n,&word); if(word!=expected||y!=a+expected)return 11;
    digest=(digest*0x9e3779b97f4a7c15UL)^y;
  }
  printf("%016lx %lu %.0f\n",digest,m,d);return 0;
}
"""
negative = {
    # The retired direct exporter accepted i128. Successful
    # fallback would violate the pilot's explicit ABI scope.
    "indirect_aggregate_tail": ("struct A{int a;}; int f(int (*p)(int,...),int x){struct A a={4};return p(x,a);}", True),
    "int128_variadic": ("extern int g(int,...); int f(__int128 x){return g(1,x);}", True),
    "unprototyped": ("int f(int (*p)()){return p(2);}", False),
    "aggregate": ("union S{void*p;long i;}; union S f(union S x){return x;}", False),
    "long_double": ("long double f(long double x){return x+1.0L;}", False),
    "vector": ("typedef int V __attribute__((vector_size(16))); V f(V x){return x+x;}", False),
    "tls": ("_Thread_local int x; int *f(void){return &x;}", False),
    "asm": ('int f(int x){asm volatile("nop" : "+r"(x));return x;}', False),
    "ms_abi": ("__attribute__((ms_abi)) int f(int x){return x;}", False),
    "weak": ("__attribute__((weak)) int f(int x){return x;}", False),
    "file_asm": ('asm(".text"); int f(void){return 1;}', False),
    "nested": ("int f(int x){int nested(int y){return x+y;} return nested(1);}", False),
}
with tempfile.TemporaryDirectory(prefix="air-llvm-via-air-") as tmp:
    wd=Path(tmp)
    (wd/"producer.c").write_text(src); (wd/"oracle.c").write_text(oracle)
    cmds=[]
    def run(*cmd, expect_fail=False, env=None, ret=False):
        result=sp.run(cmd,cwd=wd,env=env,text=True,capture_output=True,timeout=60)
        cmds.append((cmd,result.returncode,result.stdout,result.stderr))
        if bool(result.returncode)!=expect_fail:
            raise AssertionError((cmd,result.returncode,result.stdout,result.stderr))
        return result if ret else result.stdout
    # Independent reference, plus genuine reciprocal ABI calls into each
    # compiled producer. The guarded Driver Clang sees IR only, never C.
    guard=wd/"tools";guard.mkdir();clog=wd/"clang.jsonl"
    gc=guard/"clang"
    gc.write_text(f"""#!/usr/bin/env python3
import sys,os,json
a=sys.argv[1:]
with open({str(clog)!r},"a") as f: print(json.dumps(a),file=f)
if not any(a[i:i+2]==["-x","ir"] for i in range(len(a))) or any(x.endswith((".c",".i")) for x in a):
    sys.exit("not an LLVM IR assembly invocation")
os.execv({clang!r},[{clang!r},*a])
""");gc.chmod(0o755)
    for name in ("as","gcc"):
        p=guard/name;p.write_text("#!/bin/sh\necho unexpected external native tool >&2\nexit 99\n");p.chmod(0o755)
    env=dict(os.environ,PATH=str(guard)+os.pathsep+os.environ.get("PATH",""))
    env.pop("AIRCC_AS",None)
    env.pop("AIRCC_CLANG",None)
    run(gcc,"-O2","producer.c","oracle.c","-o","reference")
    expected=run("./reference")
    # Two distinct C compilers must agree on the reference.
    run(clang,"-O2","producer.c","oracle.c","-o","reference-clang")
    assert run("./reference-clang")==expected
    for host in (gcc,clang):
        run(host,"-O2","-c","oracle.c","-o",Path(host).name+".o")
    checks=0
    for level in ("0","2","3"):
        optflag="-O"+level
        if stock:
            run(stock,optflag,"-c","producer.c","-o","stock-native.o")
            run(aircc,optflag,"-c","producer.c","-o","default-native.o")
            assert (wd/"stock-native.o").read_bytes()==(wd/"default-native.o").read_bytes()
        run(aircc,optflag,"-emit-llvm","-S","producer.c","-o","new.ll",env=env)
        text=(wd/"new.ll").read_text()
        assert marker in text and "target triple" in text
        for needle in ("signext i8","zeroext i8","signext i16","zeroext i16","zeroext i1"):
            assert needle in text,needle
        if opt:run(opt,"-passes=verify","-disable-output","new.ll")
        run(clang,optflag,"-x","ir","-c","new.ll","-o","new.o")
        run(aircc,optflag,"-emit-llvm","-c","producer.c","-o","new.bc",env=env)
        assert (wd/"new.bc").read_bytes()[:4]==b"BC\xc0\xde"
        for host in (gcc,clang):
            for artifact in ("new.o","new.bc"):
                obj=artifact
                if artifact.endswith(".bc"):
                    run(clang,optflag,"-c",artifact,"-o","from_bc.o");obj="from_bc.o"
                run(host,Path(host).name+".o",obj,"-o","linked")
                assert run("./linked")==expected
                checks+=1
        print("O"+level+": text and bitcode verified, GCC+Clang host calls match")
    # Preprocessed input and optional genuine Full/ThinLTO serialization.
    run(gcc,"-E","producer.c","-o","producer.i")
    run(aircc,"-O2","-S","-emit-llvm","producer.i","-o","preprocessed.ll",env=env)
    assert marker in (wd/"preprocessed.ll").read_text()
    run(clang,"-O2","-c","preprocessed.ll","-o","preprocessed.o")
    run(gcc,Path(gcc).name+".o","preprocessed.o","-o","linked")
    assert run("./linked")==expected
    checks+=1
    if shutil.which("ld.lld"):
        for lto in ("thin","full"):
            run(aircc,"-O2","-emit-llvm","-c","-flto="+lto,"producer.c","-o","lto.bc",env=env)
            run(clang,"-fuse-ld=lld","-flto="+lto,"-O2",Path(clang).name+".o","lto.bc","-o","linked")
            assert run("./linked")==expected
            checks+=1
    # Fail closed: no published output, no invocation of external Clang for
    # rejected source, no fallback even when legacy can compile the source.
    for name,(source,legacy_valid) in negative.items():
        p=wd/(name+".c");p.write_text(source)
        for stage,ext in (("-S",".ll"),("-c",".bc")):
            out=wd/("bad"+ext);out.unlink(missing_ok=True)
            before=clog.read_bytes()
            r=run(aircc,"-O2","-emit-llvm",stage,str(p),"-o",str(out),env=env,expect_fail=True,ret=True)
            assert not out.exists() and clog.read_bytes()==before, (name,r.stderr)
            if legacy_valid: assert "AIR LLVM" in r.stderr,(name,r.stderr)
            # Keep previous successful result instead of clobbering it.
            out.write_bytes(b"prior-artifact")
            r=run(aircc,"-O2","-emit-llvm",stage,str(p),"-o",str(out),env=env,expect_fail=True,ret=True)
            assert out.read_bytes()==b"prior-artifact" and clog.read_bytes()==before
            out.unlink()
        print("rejected",name)
    # Direct frontend calls (the public driver already stages its own
    # output) must also retain a preexisting artifact on adapter rejection.
    fe=Path(aircc).with_name("airc23-fe")
    if fe.is_file():
        prior=wd/"prior.ll";prior.write_bytes(b"prior-artifact")
        run(str(fe),"--emit-llvm-ir","-o",str(prior),"int128.c",expect_fail=True)
        assert prior.read_bytes()==b"prior-artifact"
        prior.unlink()
        run(str(fe),"--emit-llvm-ir","-o",str(prior),"int128.c",expect_fail=True)
        assert not prior.exists()
    (wd/"oldstyle.c").write_text("int f(x) int x; { return x; }\n")
    run(aircc,"-std=gnu17","-emit-llvm","-S","oldstyle.c","-o","oldstyle.ll",env=env,expect_fail=True)
    assert not (wd/"oldstyle.ll").exists()

    # Real explicit traps must not be weakened into source UB. Normal path
    # returns 23; abnormal path is required to signal through independently
    # compiled caller. We deliberately do not execute source-UB branches.
    (wd/"trap.c").write_text("int f(int x){if(x)__builtin_trap();return 23;}\n")
    (wd/"trap_host.c").write_text("int f(int); int main(int n,char **v){return f(n>1)!=23;}\n")
    for level in ("0","2","3"):
        run(aircc,"-O"+level,"-emit-llvm","-S","trap.c","-o","trap.ll",env=env)
        assert "@llvm.trap" in (wd/"trap.ll").read_text()
        run(clang,"-O"+level,"-c","trap.ll","-o","trap.o")
        run(gcc,"trap_host.c","trap.o","-o","trap_exe")
        run("./trap_exe")
        trap=run("./trap_exe","trigger",expect_fail=True,ret=True)
        assert trap.returncode in (-signal.SIGILL,-signal.SIGTRAP,-signal.SIGABRT),trap.returncode

    for flags in (["-emit-llvm"],["-emit-llvm","-E"],
                  ["-emit-llvm","-S","-flto=thin"],["-emit-llvm","-c","-g"],
                  ["-emit-llvm","-S","-mabi=ms"],["-emit-llvm","-S","-ffreestanding"],
                  ["-emit-llvm","-S","--target=aarch64-linux-gnu"],
                  ["-emit-llvm","-S","-fprofile-use=missing"],
                  ["-emit-llvm","-S","-ffp-contract=on"],
                  ["--air-llvm-via-air","-emit-llvm","-S"],
                  ["--no-air-llvm-via-air","-emit-llvm","-S"]):
        out=wd/"bad.out";out.unlink(missing_ok=True)
        args=flags
        run(aircc,*args,"producer.c","-o",str(out),env=env,expect_fail=True)
        assert not out.exists(),args
    # The driver passes Clang genuine IR only; all successful -c invocations
    # were observed, and no rejected compilation reached it.
    assert len(clog.read_text().splitlines())>=3
    trace=run(aircc,"-###","-O2","-S","-emit-llvm","producer.c","-o","dry.ll",ret=True)
    assert "--emit-llvm-ir" in trace.stderr and not (wd/"dry.ll").exists()
    print(f"{checks} linked AIR LLVM controls match reference {expected.strip()}; fail-closed checks passed")
