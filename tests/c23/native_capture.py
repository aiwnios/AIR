#!/usr/bin/env python3
"""Verify lazy diagnostic scratch in the actual native AIRcc driver."""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

cc=Path(sys.argv[1]).resolve()
fe=cc.with_name("airc23-fe")
with tempfile.TemporaryDirectory(prefix="air-native-capture-") as work:
    p=Path(work)
    scratch=p/"tmp"
    scratch.mkdir()
    (p/"good.c").write_text("#warning native capture fixture\nint answer(void){return 42;}\n")
    (p/"bad.c").write_text("int bad = ;\n")
    env=dict(os.environ,TMPDIR=str(scratch))
    # Do not let a caller's overrides obscure which selector is exercised.
    for key in ("AIRCC_FE","AIRCC_NO_INPROC"):
        env.pop(key,None)
    selected=(
        ("embedded/default",[],{}),
        ("verbose",["-v"],{}),
        ("forced",[],{"AIRCC_NO_INPROC":"1"}),
        ("explicit",["--air-fe="+str(fe)],{}),
        ("environment",[],{"AIRCC_FE":str(fe)}),
    )
    reference=None
    for name,flags,extend in selected:
        def run(*args):
            q=sp.run([cc,*flags,"-fintegrated-as",*args],cwd=p,
                     env=dict(env,**extend),capture_output=True,timeout=30)
            assert not list(scratch.iterdir()),(name,list(scratch.iterdir()))
            return q
        out=p/"good.o"
        out.unlink(missing_ok=True)
        q=run("-c","good.c","-o",out)
        assert q.returncode==0,(name,q.returncode,q.stderr)
        assert b"native capture fixture" in q.stderr,(name,q.stderr)
        assert out.read_bytes().startswith(b"\x7fELF")
        if reference is None:reference=out.read_bytes()
        else:assert out.read_bytes()==reference,name
        bad=p/"bad.o"
        q=run("-c","bad.c","-o",bad)
        assert q.returncode==1 and b"error:" in q.stderr,(name,q.returncode,q.stderr)
        assert not bad.exists(),name
        q=run("-###","-c","good.c","-o","dry.o")
        assert q.returncode==0 and not (p/"dry.o").exists(),name
        print(name,"ELF, diagnostics and scratch cleanup OK")
