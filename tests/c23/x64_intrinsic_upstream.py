#!/usr/bin/env python3
"""Build original pinned xxHash/LZ4/zlib source (no network, no source changes)."""
import argparse
from pathlib import Path
import subprocess as sp
import tempfile

PINS = {'xxhash':'e626a72bc2321cd320e953a0ccf1584cad60f363',
        'lz4':'ebb370ca83af193212df4dcbadcc5d87bc0de2f0',
        'zlib':'51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf'}
GOLD={'xxhash':['2788fd4f162f10c4','3f0aa8353b4e42ec'],
      'lz4':['1862218 7e9c6cbd748943b3'],'zlib':['1229605 1644020de83693b6']}
MODES=[('xxhash','scalar',['-DXXH_VECTOR=0']),('xxhash','sse2',['-msse2','-DXXH_VECTOR=1']),
       ('xxhash','avx2',['-mavx2','-DXXH_VECTOR=2']),
       ('xxhash','avx512f',['-mavx512f','-DXXH_VECTOR=3']),('lz4','baseline',[]),('zlib','baseline',[])]
def command(argv,where):
    return sp.check_output(list(map(str,argv)),cwd=where,text=True).strip()
def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--sources',type=Path,required=True,help='directory of three Git checkouts, named xxhash, lz4, zlib')
    p.add_argument('--air',type=Path,required=True);p.add_argument('--ref',action='append',default=[])
    a=p.parse_args();sources=a.sources.resolve()
    harness=Path(__file__).resolve().parent/'realbuild/project_smoke/bench.c'
    cpuflags=set(Path('/proc/cpuinfo').read_text().split())
    for name,pin in PINS.items():
        src=sources/name
        if command(['git','rev-parse','HEAD'],src)!=pin: raise ValueError(f'{src}: expected {pin}')
        sp.run(['git','diff','--quiet','HEAD','--'],cwd=src,check=True)
    with tempfile.TemporaryDirectory() as work:
        for name,mode,flags in MODES:
            src=sources/name;inc=src;files=[src/'xxhash.c']
            if name=='lz4':inc=src/'lib';files=[inc/'lz4.c']
            if name=='zlib':files=[src/(f+'.c') for f in 'adler32 compress crc32 deflate infback inffast inflate inftrees trees uncompr zutil'.split()]
            # All project objects and the project exercise use the *same* C compiler.
            for compiler in [a.air.resolve(),*a.ref]:
                for j,f in enumerate(files+[harness]):
                    command([compiler,'-O2','-std=gnu11','-D_GNU_SOURCE','-DB_'+name.upper(),'-I',inc,*flags,'-c',f,'-o',f'{j}.o'],work)
                command(['cc',*(f'{i}.o' for i in range(len(files)+1)),'-lm','-o','program'],work)
                if mode in ('avx2','avx512f','sse2') and mode not in cpuflags:
                    print(name,mode,compiler,'compiled only',flush=True);continue
                ans=[command(['./program',n],work) for n in ((2,67) if name=='xxhash' else (2,))]
                if ans!=GOLD[name]:raise RuntimeError(f'{name} {mode} {compiler}: {ans}, expected {GOLD[name]}')
                print(name,mode,compiler,*ans,flush=True)
if __name__=='__main__':main()
