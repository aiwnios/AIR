#!/usr/bin/env python3
"""Compare preprocessing tokens, not parser/codegen results. No target execution.

The candidate probe links only original AIR frontend preprocessing sources.
GCC is solely an independent reference for its own upstream PP fixtures.
Inputs are existing, unchanged upstream checkouts; nothing is fetched.
"""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess as sp
import tempfile

ROOT=Path(__file__).resolve().parents[3]
SRC=ROOT/'c23/frontend'
GCC_RUN=["va-opt.c",*(f"va-opt-{n}.c" for n in (2,3,4,5,7,8,9,10)),
         *(f"embed-{n}.c" for n in (1,2,13,15,17,20,21,22,23,24,25,28,29))]
GCC_FAIL=["va-opt-6.c","va-opt-error.c",*(f"embed-{n}.c" for n in (3,4,7,8,9,16,18,27))]
def main():
    a=argparse.ArgumentParser(description=__doc__)
    a.add_argument('--probe',type=Path,help='existing pp_probe, e.g. from another build')
    a.add_argument('--tinycc',type=Path,help='TinyCC source root')
    a.add_argument('--gcc-src',type=Path,help='GCC source root')
    a.add_argument('--clang-src',type=Path,help='root containing clang/test/C/C23')
    a.add_argument('--linux',type=Path,help='Linux source root; runs actual cc-version.sh')
    a.add_argument('--json',type=Path);a=a.parse_args()
    if not any((a.tinycc,a.gcc_src,a.clang_src,a.linux)):a.error('supply at least one source root')
    with tempfile.TemporaryDirectory() as d:
        d=Path(d);probe=a.probe.resolve() if a.probe else d/'probe'
        if not a.probe:
            sp.run([os.environ.get('CC','cc'),'-O2','-std=gnu11','-I',SRC,
                    *(SRC/(s+'.c') for s in ('lex','common','pp')),
                    ROOT/'tests/c23/frontend/pp_probe.c','-o',probe],check=True)
        results=[]
        def record(suite,case,condition,detail='',digest=None):
            results.append(dict(suite=suite,case=case,ok=bool(condition),detail=detail,token_sha256=digest))
        def run(*cmd,data=None,cwd=None):
            return sp.run(cmd,input=data,cwd=cwd,capture_output=True,timeout=60)
        def tokens(b):
            r=run(probe,'--read-tokens','-',data=b);r.check_returncode();return r.stdout
        def digest(b):return hashlib.sha256(b).hexdigest()
        if a.tinycc:
            p=a.tinycc.resolve()/'tests/pp'
            for f in sorted(p.glob('*.c')):
                r=run(probe,'--tokens',f.name,cwd=p)
                exp=f.with_suffix('.expect').read_bytes()
                if f.name=='16.c':
                    # TinyCC gives the warning line. AIR also reports the
                    # column of A and points back to its first definition.
                    warning=exp.strip().replace(b'16.c:3:',b'16.c:3:9:',1)
                    note=b'16.c:2:9: note: this is the location of the previous definition'
                    ok=not r.returncode and not r.stdout and r.stderr.splitlines()==[warning,note]
                    record('TinyCC',f.name,ok,'redefinition warning and previous definition note',digest(r.stderr))
                else:
                    ref=tokens(exp)
                    record('TinyCC',f.name,not r.returncode and r.stdout==ref,
                           r.stderr.decode(errors='replace')[:240],digest(r.stdout))
        if a.gcc_src:
            p=a.gcc_src.resolve()/'gcc/testsuite/c-c++-common/cpp'
            for name in GCC_RUN+GCC_FAIL:
                f=p/name
                if not f.exists():record('GCC',name,False,'fixture missing');continue
                args=['-std=gnu23','-E','-P','--embed-dir',p/'embed-dir',f]
                ref=run(os.environ.get('ORACLE_GCC','gcc'),*args[:3],f'--embed-dir={p}/embed-dir',f)
                ours=run(probe,'--tokens',*args)
                if name in GCC_FAIL:
                    record('GCC',name,ref.returncode!=0 and ours.returncode!=0,
                           'first rejection only; diagnostic count/wording not compared')
                    continue
                # GCC re-encodes long #embed results in saved output. Decode
                # independently of the candidate before lexical comparison.
                pattern=rb'#embed\s+"\."\s+__gnu__::__base64__\s*\(\s*((?:"[A-Za-z0-9+/=]*"\s*)+)\)'
                def decode(m):
                    raw=base64.b64decode(b''.join(re.findall(rb'"([^"]*)"',m[1])),validate=True)
                    return b','.join(str(v).encode() for v in raw)
                canonical=re.sub(pattern,decode,ref.stdout.replace(bytes((92,10)),b''))
                expected=tokens(canonical)
                detail=ours.stderr.decode(errors='replace')[:240] or ref.stderr.decode(errors='replace')[:240]
                if not detail and expected!=ours.stdout:
                    x=expected.splitlines();y=ours.stdout.splitlines();idx=next((i for i,(l,r) in enumerate(zip(x,y)) if l!=r),min(len(x),len(y)))
                    detail=f'first differing token {idx}: reference {x[idx:idx+2]!r}, candidate {y[idx:idx+2]!r}'
                record('GCC',name,not ref.returncode and not ours.returncode and expected==ours.stdout,detail,digest(ours.stdout))
            dep=run(probe,'--deps','--embed-dir',p/'embed-dir',p/'embed-6.c')
            expected={p/'embed-6.c',p/'embed-dir/magna-carta.txt',p/'embed-dir/embed-1.inc',p/'embed-dir/embed-4.c',p/'embed-3.c'}
            record('GCC','embed-6.c',not dep.returncode and {Path(os.fsdecode(f)).resolve() for f in dep.stdout.splitlines()}==expected,
                   'resource dependency set, not syntax-only fixture')
        if a.clang_src:
            p=a.clang_src.resolve()/'clang/test/C/C23'
            pos=p/'n3033.c';neg=p/'n3033_2.c'
            r=run(probe,'--tokens','-std=c23',pos)
            expected=b'\n'.join(re.findall(rb'^// CHECK: (.*)$',pos.read_bytes(),re.M))
            record('Clang',pos.name,not r.returncode and r.stdout==tokens(expected),'upstream CHECK spellings, token normalized',digest(r.stdout))
            r=run(probe,'--tokens','-std=c23',neg)
            record('Clang',neg.name,r.returncode!=0 and b'##' in r.stderr,'invalid ## in __VA_OPT__')
        if a.linux:
            p=a.linux.resolve()
            r=run(probe,'-dM','-E','-',data=b'')
            record('Linux','sched_ext endianness grep',not r.returncode and b'#define __BYTE_ORDER__ __ORDER_LITTLE_ENDIAN__' in r.stdout.splitlines())
            r=run(probe,'-dM','-E','-x','c','/dev/null')
            record('Linux','tools/scripts/Makefile.include: CC_NO_CLANG',not r.returncode and b'__clang__' not in r.stdout)
            r=run(p/'scripts/cc-version.sh',probe)
            record('Linux','scripts/cc-version.sh: unsupported identity',r.returncode==1 and b'unknown C compiler' in r.stderr,'expected limitation: no forged GCC/Clang ID')
        if a.json:a.json.write_text(json.dumps(results,indent=2)+'\n')
        for s in sorted({r['suite'] for r in results}):
            rr=[r for r in results if r['suite']==s];print(f'{s}: {sum(r["ok"] for r in rr)}/{len(rr)} checks')
        for r in results:
            if not r['ok']:print(f'FAIL {r["suite"]} {r["case"]}: {r["detail"]}')
        return 0 if all(r['ok'] for r in results) else 1
if __name__=='__main__':raise SystemExit(main())
