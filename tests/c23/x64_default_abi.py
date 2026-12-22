#!/usr/bin/env python3
"""Exercise ELF calling-convention defaults and overrides with actual GCC peers."""
from pathlib import Path
import platform
import subprocess as sp
import sys
import tempfile

HEADER = r"""
#define SYSV __attribute__((__sysv_abi__))
#define MS __attribute__((ms_abi))
#define ARGS long a,long b,long c,long d,long e,long f
_Static_assert(sizeof(long)==8 && sizeof(void*)==8, "ABI flag preserves ELF LP64");

typedef long (*default_cb)(ARGS);
typedef long (SYSV *sysv_cb)(ARGS);
typedef long (MS *ms_cb)(ARGS);
#if DEFAULT_MS
_Static_assert(__builtin_types_compatible_p(default_cb,ms_cb), "MS default type");
_Static_assert(!__builtin_types_compatible_p(default_cb,sysv_cb), "SysV override");
#else
_Static_assert(__builtin_types_compatible_p(default_cb,sysv_cb), "SysV default type");
_Static_assert(!__builtin_types_compatible_p(default_cb,ms_cb), "MS override");
#endif

struct pair { long left,right; };
extern long default_call(ARGS);
extern __typeof__(default_call) default_alias;
extern long explicit_sysv(ARGS) SYSV;
extern MS long explicit_ms(ARGS);
extern SYSV struct pair sysv_record(struct pair p,long add);
extern SYSV long bridge(default_cb d,sysv_cb s,ms_cb m,long bias);
"""

PROVIDER = r"""
#define WEIGHTED (a+2*b+3*c+4*d+5*e+6*f)
long default_call(ARGS) { return WEIGHTED+1; }
extern __typeof__(default_call) default_alias __attribute__((alias("default_call")));
SYSV long explicit_sysv(ARGS) { return WEIGHTED+2; }
long MS explicit_ms(ARGS) { return WEIGHTED+3; }
SYSV struct pair sysv_record(struct pair p,long add) {
    return (struct pair){p.left+add,p.right-add};
}
SYSV long bridge(default_cb d,sysv_cb s,ms_cb m,long bias) {
    return d(1,-2,3,14,25,bias)
           + 3*s(3,41,-5,9,16,bias+1)
           + 7*m(77,0,9,110,-21,bias-1)
           + default_alias(3,-4,-1,88,21,bias);
}
"""

CALLER = r"""
SYSV extern int puts(const char *);
static long default_local(ARGS) { return a+2*b+3*c+4*d+5*e+6*f+5; }
static SYSV long sysv_local(ARGS) { return a+2*b+3*c+4*d+5*e+6*f+6; }
static MS long ms_local(ARGS) { return a+2*b+3*c+4*d+5*e+6*f+7; }

/* Linux CRT still invokes main with SysV, including argc and argv. */
SYSV int main(int argc,char **argv) {
    if (argc!=2 || argv[1][0]!='*') return 1;
    volatile long x=-2;
    if (default_call(2,x,7,9,11,13)!=189) return 2;
    if (default_alias(2,x,7,9,11,13)!=189) return 3;
    if (explicit_sysv(2,x,7,9,11,13)!=190) return 4;
    if (explicit_ms(2,x,7,9,11,13)!=191) return 5;
    struct pair r=sysv_record((struct pair){20,18},x);
    if (r.left!=18 || r.right!=20) return 6;
    if (bridge(default_local,sysv_local,ms_local,x)!=4172) return 7;
    return puts("mixed x64 ABI success")<0;
}
"""

REJECT = [
    ("conflicting attributes", ["-mabi=ms"],
     "int __attribute__((ms_abi,sysv_abi)) f(int);", "conflicting ms_abi and sysv_abi"),
    ("conflicting attributes through a typedef", [],
     "typedef int __attribute__((ms_abi)) F(int); extern __attribute__((sysv_abi)) F f;",
     "conflicting ms_abi and sysv_abi"),
    ("implicit callback ABI mismatch", ["-mabi=ms"],
     "extern long f(long); long (__attribute__((sysv_abi)) *p)(long)=f;",
     "different function calling conventions"),
    ("redeclaration ABI mismatch", ["-mabi=sysv"],
     "long f(long); long __attribute__((ms_abi)) f(long);", "conflicting types"),
    ("hosted main default", ["-mabi=ms"],
     "int main(int argc,char **p){return argc + (p==0);}", "hosted ELF main requires sysv_abi"),
    ("hosted main assembler label", ["-mabi=ms"],
     'int entry(int n,char **p) __asm__("main"); int entry(int n,char **p){return n+(p==0);}',
     "hosted ELF main requires sysv_abi"),
    ("hosted main alias", ["-mabi=ms"],
     'int entry(int n,char **p){return n+(p==0);}'
     'extern __typeof__(entry) main __attribute__((alias("entry")));',
     "hosted ELF main requires sysv_abi"),
    ("unsupported MS aggregate entry", ["-mabi=ms"],
     "struct S{int a;}; struct S f(struct S x){return x;}", "requires a scalar or void result"),
    ("unsupported MS variadic entry", ["-mabi=ms"],
     "int f(int a,...){return a;}", "requires a non-variadic fixed prototype"),
    ("unsupported MS variadic call", ["-mabi=ms"],
     "extern int f(int,...); __attribute__((sysv_abi)) int g(void){return f(1,2);}",
     "ms_abi calls require a fixed prototype"),
    ("implicit declaration must use the TU default", ["-mabi=ms","-std=gnu89"],
     "__attribute__((sysv_abi)) int g(void){return f(1);}", "ms_abi calls require a fixed prototype"),
    ("ABI requires a function type", [],
     "int __attribute__((sysv_abi)) var;", "requires a function type"),
]


def run(args, **kw):
    p=sp.run(args, stdout=sp.PIPE, stderr=sp.PIPE, **kw)
    if p.returncode:
        raise AssertionError(f"{args}: exited {p.returncode}\n{p.stderr.decode()}")
    return p


def check(air, gcc, d):
    provider=d/"provider.c"
    caller=d/"caller.c"
    provider.write_text(HEADER+PROVIDER)
    caller.write_text(HEADER+CALLER)
    pairs=0
    for mode in ("sysv","ms"):
        flags=[f"-mabi={mode}",f"-DDEFAULT_MS={int(mode=='ms')}", "-std=gnu17", "-fno-builtin", "-Werror"]
        for opt in ("-O0","-O2"):
            for name, cc in (("air",air),("gcc",gcc)):
                for source in (provider,caller):
                    run([cc,opt,*flags,"-c",str(source),"-o",str(d/f"{source.stem}-{name}.o")])
            for caller_cc in ("air","gcc"):
                for provider_cc in ("air","gcc"):
                    exe=d/"linked"
                    # The normal Linux link uses SysV CRT regardless of source default.
                    run([air,"-mabi="+mode,str(d/f"caller-{caller_cc}.o"),
                         str(d/f"provider-{provider_cc}.o"),"-o",str(exe)])
                    out=run([str(exe),"*"]).stdout
                    assert out==b"mixed x64 ABI success\n", out
                    pairs+=1

    # win64 is the public name of the same Microsoft ABI preset as ms.
    # Check bytes against the last MS/-O2 provider and link a GCC caller.
    alias=d/"provider-win64.o"
    for spelling in ("win64","MS"):
        run([air,"-O2","-mabi="+spelling,"-DDEFAULT_MS=1","-std=gnu17","-fno-builtin",
             "-Werror","-c",str(provider),"-o",str(alias)])
        assert alias.read_bytes()==(d/"provider-air.o").read_bytes()
        run([air,"-mabi="+spelling,str(d/"caller-gcc.o"),str(alias),"-o",str(d/"alias")])
        assert run([str(d/"alias"),"*"]).stdout==b"mixed x64 ABI success\n"

    # An explicit/last SysV choice changes no emitted bytes on regular inputs.
    files=[]
    source=d/"default.c"
    source.write_text("long f(long a,long b,long c,long d,long e,long f,long g)"
                      "{return 3*a+5*b+7*c+9*d+11*e+13*f+15*g;}\n"
                      "int main(void){return f(1,2,3,4,5,6,7)!=308;}\n")
    for args in ([],["-mabi=sysv"],["-mabi=ms","-mabi=sysv"],
                 ["-mabi=ms","-mabi=native"],["-mabi=ms","-mabi=default"]):
        out=d/"same.o"
        run([air,*args,"-O2","-c",str(source),"-o",str(out)])
        files.append(out.read_bytes())
    assert all(obj==files[0] for obj in files[1:])

    # win64 is a documented alias for ms and changes no emitted bytes.
    alias=d/"alias.c"
    alias.write_text("long f(long a,long b){return 3*a+b;}\n")
    for name,args in (("ms",["-mabi=ms"]),("win64",["-mabi=win64"])):
        run([air,*args,"-O2","-c",str(alias),"-o",str(d/f"alias-{name}.o")])
    assert (d/"alias-ms.o").read_bytes()==(d/"alias-win64.o").read_bytes(), \
        "win64 alias changed emitted bytes"

    # Response files and one-step hosted compilation forward only to frontend.
    response=d/"args.rsp"
    response.write_text(f'-mabi=sysv -mabi=ms -DDEFAULT_MS=1 -O2 "{caller}" "{provider}" -o "{d/"rsp"}"')
    run([air,"@"+str(response)])
    assert run([str(d/"rsp"),"*"]).stdout==b"mixed x64 ABI success\n"
    commands=run([air,"-###","@"+str(response)]).stderr.decode().splitlines()
    assert sum("-mabi=ms" in cmd for cmd in commands)==2, commands
    assert all("airc23-fe" in cmd for cmd in commands if "-mabi=ms" in cmd), commands
    assert not any("-mabi=sysv" in cmd for cmd in commands), commands

    for name,args,code,msg in REJECT:
        source.write_text(code+"\n")
        out=d/"reject.o"
        p=sp.run([air,*args,"-c",str(source),"-o",str(out)], capture_output=True, text=True)
        assert p.returncode and msg in p.stderr and not out.exists(),(name,p.stderr)
    # Invalid options must fail on an otherwise valid translation unit.
    source.write_text("int f(void){return 1;}\n")
    for args,msg in ((["-mabi=bogus"],"unknown ABI preset"),
                     (["-mabi="],"empty -mabi="),
                     (["-mabi=aapcs64"],"-mabi= expects sysv or ms"),
                     (["-mabi=ms","-m16"],"requires the x86-64 C target")):
        p=sp.run([air,*args,"-c",str(source),"-o",str(d/"reject.o")],
                 capture_output=True,text=True)
        assert p.returncode and msg in p.stderr,(args,p.stderr)

    # Valid shared-library presets that C cannot implement must not be
    # ignored, including when a late -std=holyc cannot dispatch.
    fe=Path(air).with_name("airc23-fe")
    profiles=("templeos-bridge","templeos-native","aiwnios-sysv","ms,int-args=3","aapcs64")
    controls=[
        (tool,ext,[*flags,"-mabi="+preset],"expects sysv or ms")
        for preset in profiles
        for tool,ext,flags in ((air,".o",["-c"]),(str(fe),".s",[]))
    ]
    controls += [
        (air,".o",["-O2","-std=holyc","-mabi=templeos-bridge","-c"],"expects sysv or ms"),
        (str(fe),".s",["-std=holyc","-mabi=templeos-bridge"],"expects sysv or ms"),
        (str(fe),".s",["-mabi="],"empty -mabi="),
    ]
    for tool,ext,flags,msg in controls:
        out=d/("rejected-profile"+ext)
        p=sp.run([tool,*flags,str(source),"-o",str(out)],capture_output=True,text=True)
        assert p.returncode and msg in p.stderr and not out.exists(),p.stderr

    source.write_text("int main(int argc,char **argv){return argc + (argv==0);}\n")
    run([air,"-ffreestanding","-mabi=ms","-c",str(source),"-o",str(d/"standalone.o")])
    print(f"{pairs} checked native ABI links, response-file link, exact default objects, "
          f"{len(REJECT)+len(controls)+3} targeted rejections")


if __name__=="__main__":
    if platform.system()!="Linux" or platform.machine() not in ("x86_64","amd64"):
        sys.exit(77)
    with tempfile.TemporaryDirectory(prefix="air-abi-default-") as directory:
        check(sys.argv[1],sys.argv[2],Path(directory))
