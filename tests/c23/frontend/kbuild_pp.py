#!/usr/bin/env python3
"""Replay the preprocessing portion of an existing Kbuild .i command, no object build.

Use --kbuild-dir for a configured, prepared kernel output directory; positional
targets are existing *.i paths relative to that directory. The explicit
--gnu-identity option is ONLY a comparative probe for GCC-configured source.
No invocation of another frontend or assembler is possible in the probe.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess as sp

def replay(repo,probe,target,compat):
    f=repo/Path(target).parent/('.'+Path(target).name+'.cmd')
    cmd=shlex.split(f.read_text().splitlines()[0].split(' := ',1)[1])
    if '-E' not in cmd or cmd[-2]!=target:
        raise ValueError(f'not a Kbuild .i preprocessing command: {f}')
    out=[];unmodeled=[];i=1
    while i<len(cmd)-1:
        s=cmd[i];i+=1
        if s in ('-include','-I'):
            out.extend((s,cmd[i]));i+=1
        elif s=='-o':i+=1
        elif s=='-E' or s.startswith(('-I','-D','-U')) or s in ('-fshort-wchar','-ffreestanding','-std=gnu11'):out.append(s)
        elif s=='-funsigned-char':out.append('-D__CHAR_UNSIGNED__=1')
        elif s in ('-Os','-O1','-O2','-O3'):
            out.append('-D__OPTIMIZE__=1')
            if s=='-Os':out.append('-D__OPTIMIZE_SIZE__=1')
        elif s in ('-mno-sse','-mno-sse2','-mno-mmx','-mno-avx'):
            out.append('-U__'+s[5:].replace('-','_').upper()+'__')
        elif s=='-nostdinc':pass # Probe searches only explicitly provided directories.
        else:unmodeled.append(s)
    if compat:
        major,minor,patch=compat.split('.');out.extend(('-D__GNUC__='+major,'-D__GNUC_MINOR__='+minor,'-D__GNUC_PATCHLEVEL__='+patch))
    a=sp.run([probe,'--tokens',*out,cmd[-1]],cwd=repo,capture_output=True,timeout=90)
    return dict(target=target,compiler_identity_override=compat,returncode=a.returncode,
                tokens=a.stdout.count(b'\n'),sha256=hashlib.sha256(a.stdout).hexdigest(),
                first_diagnostic=a.stderr.splitlines()[:1][0].decode(errors='replace') if a.stderr else '',
                ignored_flags=unmodeled,actual_probe_args=out)
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--probe',required=True,type=Path)
    p.add_argument('--kbuild-dir',required=True,type=Path)
    p.add_argument('--gnu-identity',help='explicit MAJOR.MINOR.PATCH from reference .config')
    p.add_argument('targets',nargs='+')
    a=p.parse_args();rows=[replay(a.kbuild_dir.resolve(),a.probe.resolve(),t,a.gnu_identity) for t in a.targets]
    print(json.dumps(rows,indent=2));raise SystemExit(any(r['returncode'] for r in rows))
