"""Successful external object emission must replay diagnostics beyond 4 KiB."""
from pathlib import Path
import os, subprocess as sp, sys, tempfile
cc=str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as d:
    os.chdir(d)
    source=Path('warning.c')
    warnings=''.join('#warning ordinary_warning_number_%04d_complete_record\n'%i for i in range(160))
    for suffix in ('int foo;\n','#error final_failure_marker\n'):
        source.write_text(warnings+suffix)
        cmd=[cc,'-c','warning.c','-o','warning.o']
        env=dict(os.environ,LC_ALL='C')
        for k in ('AIRCC_FE','AIRC23_FE','AIRCC_NO_INPROC'):env.pop(k,None)
        a=sp.run(cmd,env=env,capture_output=True)
        b=sp.run(cmd,env=dict(env,AIRCC_NO_INPROC='1'),capture_output=True)
        assert a.returncode==b.returncode==(1 if suffix.startswith('#error') else 0)
        assert len(a.stderr)>4096 and a.stderr==b.stderr and b'0159_complete_record' in a.stderr
        if a.returncode:assert b'final_failure_marker' in a.stderr
print('external diagnostic replay: long warnings and failing stderr exact')
