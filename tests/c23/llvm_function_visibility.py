#!/usr/bin/env python3
"""Source ELF visibility must survive typed AIR LLVM definitions + declarations."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

p=argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--baseline")
a=p.parse_args()
cc=str(Path(a.aircc).resolve())
tools={s:shutil.which(s) for s in ("clang","gcc","ld.lld","opt","readelf")}
if not all(tools.values()):
    print("SKIP: need native + LLVM tools");raise SystemExit(77)
clang,gcc,_,opt,readelf=(tools[s] for s in ("clang","gcc","ld.lld","opt","readelf"))
def run(*cmd):
    proc=sp.run(cmd,check=True,capture_output=True,timeout=120)
    return proc.stdout.decode()
definitions=r'''
#define H __attribute__((visibility("hidden")))
#define P __attribute__((visibility("protected")))
H int hid(int x){return x+11;}
P int prot(int x){return x+22;}
int regular(int x){return x+33;}
extern H int hid2(int);
extern P int prot2(int);
int (*hid_address)(int)=hid;
int (*prot_address)(int)=prot;
int entry(int x){return hid(x)+prot(x)+regular(x)+hid2(x)+prot2(x)
    +hid_address(x)+prot_address(x);}
'''
peer=r'''
#define H __attribute__((visibility("hidden")))
#define P __attribute__((visibility("protected")))
extern H int hid(int);
extern P int prot(int);
H int hid2(int x){return x+44+hid(x);}
P int prot2(int x){return x+55+prot(x);}
'''
# External default symbol preempts default definition inside shared object.
# Protected definition binds its own component despite same symbol in main.
driver=r'''
#include <stdio.h>
extern int entry(int);
int regular(int x){return x+1000;}
int prot(int x){return x+2000;}
int main(void){
 int x=13;
 int got=entry(x);
 int want=(x+11)+(x+22)+(x+1000)+(2*x+44+11)+(2*x+55+22)+(x+11)+(x+22);
 if(got!=want){fprintf(stderr,"%d != %d\n",got,want);return 1;}
 printf("%d\n",got);
}
'''
ordinary=r'''
#include <stdio.h>
extern int entry(int);
int main(void){
 int x=13;
 int got=entry(x);
 int want=(x+11)+(x+22)+(x+33)+(2*x+44+11)+(2*x+55+22)+(x+11)+(x+22);
 if(got!=want)return 1;
 printf("%d\n",got);
}
'''
negatives={
 "internal":'__attribute__((visibility("internal"))) int f(int x){return x;}',
 "weak":'__attribute__((weak,visibility("hidden"))) int f(int x){return x;}',
 "weak_undefined":'extern __attribute__((weak,visibility("hidden"))) int f(int); int g(int x){return f(x);}',
 "alias":'int f(int x){return x;} extern __attribute__((alias("f"),visibility("hidden"))) int g(int);',
 "tls":'__thread int t; __attribute__((visibility("hidden"))) int f(void){return t;}',
}
with tempfile.TemporaryDirectory(prefix="air-llvm-visibility-") as tmp:
    d=Path(tmp); f=d/"def.c"; q=d/"peer.c"; main=d/"main.c"; plain=d/"plain.c"
    f.write_text(definitions);q.write_text(peer);main.write_text(driver);plain.write_text(ordinary)
    so=d/"libvis.so"; app=d/"app"
    for tier in ("-O0","-O2","-O3"):
        objects=[]
        for src in (f,q):
            ll=d/(src.stem+".ll");obj=d/(src.stem+".o")
            run(cc,tier,"-std=gnu11","-S","-emit-llvm",str(src),"-o",str(ll))
            ir=ll.read_text()
            if src==f:
                assert "define hidden i32 @hid(" in ir and "define protected i32 @prot(" in ir
                assert "define i32 @regular(" in ir and "define dso_local i32 @regular(" not in ir
                assert 'declare hidden i32 @"hid2"(' in ir and 'declare protected i32 @"prot2"(' in ir
            else:
                assert 'declare hidden i32 @"hid"(' in ir and 'declare protected i32 @"prot"(' in ir
            run(opt,"-passes=verify","-disable-output",str(ll))
            run(clang,tier,"-fPIC","-c",str(ll),"-o",str(obj))
            symbols=run(readelf,"-Ws",str(obj))
            for name,vis in (("hid","HIDDEN"),("prot","PROTECTED"),("hid2","HIDDEN"),("prot2","PROTECTED")):
                assert any(vis in l and l.split()[-1]==name for l in symbols.splitlines() if l.split()),symbols
            objects.append(str(obj))
            if a.baseline:
                x=d/"base-native.o";y=d/"new-native.o"
                run(a.baseline,tier,"-std=gnu11","-fPIC","-c",str(src),"-o",str(x))
                run(cc,tier,"-std=gnu11","-fPIC","-c",str(src),"-o",str(y))
                assert x.read_bytes()==y.read_bytes()

        for host in (gcc,clang):
            for native_air in (0,1):
                # Both cross-TU directions: one AIR-generated object and
                # one separately compiled host object.
                host_src=(q,f)[native_air]; h=d/"host.o"
                run(host,tier,"-fPIC","-fsemantic-interposition","-c",str(host_src),"-o",str(h))
                mixed=[objects[native_air],str(h)]
                run(host,"-shared",*mixed,"-o",str(so))
                dyn=run(readelf,"--dyn-syms","-W",str(so))
                for name in ("hid","hid2"):
                    assert not any(l.split() and l.split()[-1]==name for l in dyn.splitlines()),dyn
                for name in ("prot","prot2"):
                    assert any("PROTECTED" in l and l.split()[-1]==name for l in dyn.splitlines() if l.split()),dyn
                run(host,tier,str(main),"-L"+str(d),"-lvis","-Wl,-rpath,"+str(d),"-o",str(app))
                assert run(str(app))=="1315\n"  # C oracle checked inside.
        for mode in ("full","thin"):
            # AIR builds one BC, Clang the other. Source-level visibility
            # remains meaningful through cross-TU internalization and IPO.
            for native_air in (0,1):
                src=(f,q)[native_air];peer_src=(q,f)[native_air]
                bc=d/"air.bc";pc=d/"peer.bc"
                run(cc,tier,"-std=gnu11","-emit-llvm","-c","-flto="+mode,str(src),"-o",str(bc))
                assert bc.read_bytes()[:4]==b"BC\xc0\xde"
                run(opt,"-passes=verify","-disable-output",str(bc))
                run(clang,tier,"-flto="+mode,"-c",str(peer_src),"-o",str(pc))
                run(clang,tier,"-flto="+mode,"-fuse-ld=lld",str(bc),str(pc),str(plain),"-o",str(app))
                assert run(str(app))=="348\n"  # C oracle checked inside.
        print(tier,"shared ELF interposition and full/thin LTO match",flush=True)
    for name,s in negatives.items():
        bad=d/(name+".c");bad.write_text(s);output=d/(name+".ll")
        proc=sp.run([cc,"-std=gnu11","-S","-emit-llvm",str(bad),"-o",str(output)],capture_output=True)
        assert proc.returncode and (not output.exists() or not output.stat().st_size),(name,proc.stderr)
        print(name,"rejected",flush=True)
