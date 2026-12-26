#!/usr/bin/env python3
"""Per-invocation RISC scheduler certificate control; native x64 is inert."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
from tempfile import TemporaryDirectory

if (platform.system(), platform.machine()) != ("Linux", "x86_64"):
    sys.exit(77)
cc = str(Path(sys.argv[1]).resolve())
source = r"""
unsigned long kernel(unsigned long *restrict out, const unsigned long *restrict a,
                     const unsigned long *restrict b, unsigned n) {
  unsigned long sum=0; for(unsigned i=0;i<n;++i){out[i]=a[i]+b[i];sum+=out[i];}return sum;
}
unsigned long scalar(unsigned long *restrict p, const unsigned long *restrict q) {
  *p=9;return q[0]+q[1]+q[2]+q[3];
}
"""
oracle = r"""
#include <stdio.h>
unsigned long kernel(unsigned long *,const unsigned long *,const unsigned long *,unsigned);
unsigned long scalar(unsigned long *,const unsigned long *);
int main(void) {
  unsigned long a[32],b[32],out[32],h=123,store=0;
  for(unsigned n=0;n<32;n++) {
    for(unsigned i=0;i<32;i++){ a[i]=h+i; b[i]=h^i; out[i]=77; }
    h ^= kernel(out,a,b,n); h += scalar(&store,b)+store;
    for(unsigned i=0;i<32;i++) h=h*33+out[i];
  }
  printf("%016lx\n",h);
}
"""
env = dict(os.environ, AIR_SHARED_CIR_TRACE="1")
env.pop("AIR_SCHED_HAZARD_CERT_OFF", None)
poison = dict(env, AIR_SCHED_HAZARD_CERT_OFF="1")
with TemporaryDirectory() as tmp:
    d=Path(tmp); src=d/"fixture.c"; ref=d/"oracle.c"; src.write_text(source); ref.write_text(oracle)
    for arch in ("x86_64", "aarch64", "riscv64"):
        opts=[cc, "--target="+arch+"-linux-gnu", "-ffreestanding", "-O2"]
        def asm(*args, environment=env):
            cp=sp.run([*opts,*args,"-S",src,"-o","-"],env=environment,check=True,capture_output=True,text=True)
            count=sum(int(x) for x in re.findall(r"shared-cir-cert: C23 \S+ blocks=(\d+)",cp.stderr))
            return cp.stdout,count
        default=asm(); explicit=asm("--air-sched-hazard-cert"); off=asm("--no-air-sched-hazard-cert")
        assert default==explicit==asm(environment=poison)
        assert asm("--no-air-sched-hazard-cert","--air-sched-hazard-cert")==default
        assert asm("--air-sched-hazard-cert","--no-air-sched-hazard-cert")==off
        assert off[1]==0
        if arch=="x86_64":
            assert default==off
        else:
            assert default[1]>0,arch
            gcc, qemu=shutil.which(arch+"-linux-gnu-gcc"),shutil.which("qemu-"+arch)
            if gcc and qemu:
                exe=d/(arch+".exe"); obj=d/(arch+".o")
                sp.run([gcc,"-static","-O2",src,ref,"-o",exe],check=True)
                expected=sp.check_output([qemu,exe])
                for args in ([],["--no-air-sched-hazard-cert"]):
                    sp.run([*opts,*args,"-c",src,"-o",obj],env=env,check=True,capture_output=True)
                    sp.run([gcc,"-static","-O2",obj,ref,"-o",exe],check=True)
                    assert sp.check_output([qemu,exe])==expected,(arch,args)
        print(arch,"certificate blocks",default[1],"off",off[1])
print("typed scheduler hazard policy: defaults, last-wins, legacy env inert, RISC certificates checked")
