#!/usr/bin/env python3
"""Compare every byte of object output with and without the typed channel."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

CC = str(Path(sys.argv[1]).resolve())
HOST = sys.argv[2]
HERE = Path(__file__).resolve().parent

def run(argv, d, mode=None):
    env = {k:v for k,v in os.environ.items()
           if k not in ('AIRCC_DIRECT_OBJECT','AIRCC_DIRECT_OBJECT_TRACE')}
    if mode is not None:
        env.update(AIRCC_DIRECT_OBJECT=str(mode), AIRCC_DIRECT_OBJECT_TRACE='1')
    r = sp.run(list(map(str,argv)), cwd=d, env=env, capture_output=True,
               text=True, timeout=100)
    assert r.returncode==0, (argv,r.stderr)
    return r.stderr

def pair(src, flags, d, active=True):
    counts=[]
    for mode in (0,1):
        err=run([CC,*flags,'-fintegrated-as','-c',src,'-o',f'{mode}.o'],d,mode)
        m=re.search(r'AIRCC_DIRECT_OBJECT events=(\d+)',err)
        assert m,err
        counts.append(int(m[1]))
    assert counts[0]==0 and bool(counts[1])==active,(src,flags,counts)
    assert (d/'0.o').read_bytes()==(d/'1.o').read_bytes(),(src,flags)

with tempfile.TemporaryDirectory() as tmp:
    d=Path(tmp)
    # Includes data and code spans, static pointer relocations, hidden/weak
    # symbols, a PLT call, and input from two independent compilers.
    for flags in [['-O0'],['-O2','-fPIC'],['-O3','-ffunction-sections','-fdata-sections'],
                  ['-O2','-g','-fasynchronous-unwind-tables']]:
        pair(HERE/'provider.c',flags,d)
        run([HOST,HERE/'consumer.c','1.o','-o','test'],d)
        run([d/'test'],d)
    (d/'tls.c').write_text('_Thread_local int x=9; int tls(int k){return k+x;}')
    pair('tls.c',['-O2','-fPIC'],d)
    (d/'raw.c').write_text('__asm__(".macro unused\\n.endm"); int f(int a){return a+1;}')
    pair('raw.c',['-O2'],d,False)
    (d/'inline.c').write_text('int f(int a){__asm__ volatile ("nop"); return a+1;}')
    pair('inline.c',['-O2'],d)
    (d/'directives.c').write_text('int f(int a){__asm__ volatile ("nop; .p2align 3,,1; nop");return a;}')
    pair('directives.c',['-O2'],d,False)
    (d/'extended.c').write_text('double cvt(long double x){return (double)(x+1.L);}')
    pair('extended.c',['-O2'],d)
    (d/'plain.c').write_text('int f(int a){return a+1;}')
    # Make the header-free object-only check independent of installed sysroots.
    empty_sysroot=d/'empty-sysroot'
    empty_sysroot.mkdir()
    for target in ['aarch64-linux-gnu','riscv64-linux-gnu']:
        pair('plain.c',['-O2','-ffreestanding','--sysroot='+str(empty_sysroot),
                        '--target='+target],d,False)
    # -S, explicit external as, and hand-authored .s do not depend on the
    # compiler-only stream or a hidden binary directive in text.
    for mode in (0,1):
        assert 'AIRCC_DIRECT_OBJECT' not in run(
            [CC,'-O2','-S','plain.c','-o',f'{mode}.s'],d,mode)
    assert (d/'0.s').read_bytes()==(d/'1.s').read_bytes()
    assert '.byte ' in (d/'1.s').read_text()
    assert 'AIRCC_DIRECT_OBJECT' not in run([CC,'-c','1.s','-o','s.o'],d,1)
    assert 'AIRCC_DIRECT_OBJECT' not in run(
        [CC,'-fno-integrated-as','-c','plain.c','-o','gas.o'],d,1)
print('direct ELF stream parity: PIC, IPRA, TLS, debug, unwind, sections, asm/cross bypass and link OK')
