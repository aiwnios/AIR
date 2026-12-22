"""ThinLTO workers: actual concurrency, deterministic link, and failure cleanup."""
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

aircc = Path(sys.argv[1]).resolve()
fe = aircc.with_name("airc23-fe")
with tempfile.TemporaryDirectory(prefix="air-thin-jobs-") as directory:
    work = Path(directory)
    (work / "scratch").mkdir()
    (work / "left").mkdir()
    (work / "right").mkdir()
    units = ["app.c", "left/step.c", "right/step.c", "extra.c"]
    contents = [
        """unsigned left(unsigned),right(unsigned),extra(unsigned);
           static volatile unsigned val=5;
           int main(void){return left(val)+right(val)+extra(val)!=54;}""",
        "unsigned left(unsigned x){return x*5+2;}",
        "unsigned right(unsigned x){return x*3+1;}",
        "unsigned extra(unsigned x){return x*2+1;}",
    ]
    for path, text in zip(units, contents):
        (work / path).write_text(text)
    env = dict(os.environ, TMPDIR=str(work / "scratch"))
    base = [aircc, "-O2", "-flto=thin"]

    def run(args, expect=0, **flags):
        p = sp.run(args, cwd=work, env=dict(env, **flags), capture_output=True,
                   text=True, timeout=30)
        assert p.returncode == expect, (args, p.returncode, p.stderr)
        assert not list((work / "scratch").iterdir()), "scratch left behind"
        return p

    worker = work / "fe-probe"
    worker.write_text(f"""#!{sys.executable}
import fcntl, os, re, subprocess, sys, time
from pathlib import Path
a=sys.argv[1:]
if not any(flag.startswith('--air-lto-own=') for flag in a):
    os.execv({str(fe)!r},[{str(fe)!r},*a])
which=int(re.search(r'tu([0-9]+)\\.s$',a[a.index('-o')+1])[1])
if os.environ.get('AIR_FAIL'):
    if which==0:
        time.sleep(0.20)
    print(f'task {{which}} failed',file=sys.stderr)
    sys.exit(41+which)
def change(delta):
    with open('concurrency','a+') as f:
        fcntl.flock(f,fcntl.LOCK_EX)
        f.seek(0)
        data=f.read().split()
        current,maximum=map(int,data) if data else (0,0)
        current+=delta
        f.seek(0)
        f.truncate()
        f.write(f'{{current}} {{max(current,maximum)}}')
change(1)
Path(f'start{{which}}').touch()
expected=int(os.environ.get('AIR_TEST_WIDTH','1'))
if which<expected:
    end=time.monotonic()+10
    while sum(Path(f'start{{j}}').exists() for j in range(expected))<expected:
        if time.monotonic()>end: sys.exit(79)
        time.sleep(0.01)
time.sleep(0.12 if which==0 else 0.04)
print(f'stdout task {{which}}',flush=True)
print(f'stderr task {{which}}',file=sys.stderr,flush=True)
status=subprocess.call([{str(fe)!r},*a])
change(-1)
sys.exit(status)
""")
    worker.chmod(0o755)
    serial = run([*base, "--air-thin-jobs=1", *units, "-o", "serial"], AIRC23_FE=str(worker))
    assert (work / "concurrency").read_text() == "0 1"
    (work / "concurrency").unlink()
    for path in work.glob("start*"):
        path.unlink()
    # Cross-job stderr and stdout remain in input order even if job 1 wins.
    parallel = run([*base, "--air-thin-jobs=2", *units, "-o", "parallel"],
                   AIRC23_FE=str(worker), AIR_TEST_WIDTH="2")
    assert (work / "concurrency").read_text() == "0 2"
    assert serial.stdout == parallel.stdout and serial.stderr == parallel.stderr
    assert parallel.stdout.splitlines() == [f"stdout task {i}" for i in range(len(units))]
    assert parallel.stderr.splitlines() == [f"stderr task {i}" for i in range(len(units))]
    assert (work / "serial").read_bytes() == (work / "parallel").read_bytes()
    run([work / "parallel"])

    # Both separate-compilation artifacts and source jobs use identical
    # final link ordering; link flags interspersed with units stay in place.
    objects = []
    for i, path in enumerate(units):
        obj = f"unit{i}.o"
        run([*base, "-c", path, "-o", obj])
        objects.append(obj)
    run([*base, "--air-thin-jobs=1", objects[0], "-lm", *objects[1:], "-o", "obj-serial"])
    v = run([*base, "--air-thin-jobs=4", "-v", objects[0], "-lm", *objects[1:],
             "-o", "obj-parallel"])
    # Private compiler support follows all ordered user inputs, outside
    # their whole-archive state. It must not move any unit or -lm.
    support = re.escape(str(aircc.with_name("libaircc-posit.a")))
    assert re.search(
        r"^gcc .*tu0\.o -lm .*tu2\.o .*tu3\.o .*tu4\.o "
        r"-Wl,--push-state,--no-whole-archive,--as-needed " + support +
        r" -lm -Wl,--pop-state "
        r"-Wl,--push-state,--as-needed -latomic -Wl,--pop-state -o obj-parallel$",
        v.stderr, re.MULTILINE), v.stderr
    assert (work / "obj-serial").read_bytes() == (work / "obj-parallel").read_bytes()
    run([work / "obj-parallel"])

    # The second failure arrives first; deterministically return the first
    # input's code and drain the other job before deleting scratch.
    (work / "preserved").write_bytes(b"not published")
    died = run([*base, "--air-thin-jobs=2", *units[:2], "-o", "preserved"], 41,
               AIRC23_FE=str(worker), AIR_FAIL="1")
    assert died.stderr.splitlines() == ["task 0 failed", "task 1 failed"]
    assert (work / "preserved").read_bytes() == b"not published"

    # Reuse actual shared assembler dispatch even in workers and leave the
    # link output untouched when GNU as is unavailable or rejects a unit.
    real_as = shutil.which("as")
    assert real_as
    binpath = work / "tools"
    binpath.mkdir()
    assembler = binpath / "as"
    assembler.write_text(f"""#!{sys.executable}
import os,sys
if any(s.endswith('/tu1.o') for s in sys.argv):
    print("assembly job failed",file=sys.stderr)
    sys.exit(73)
os.execv({real_as!r},[{real_as!r},*sys.argv[1:]])
""")
    assembler.chmod(0o755)
    asm = run([*base, "--air-thin-jobs=2", *units, "-o", "preserved"], 73,
              PATH=str(binpath) + os.pathsep + os.environ["PATH"])
    assert "assembly job failed" in asm.stderr
    assert (work / "preserved").read_bytes() == b"not published"

    dry = run([*base, "--air-thin-jobs=32", "-###", *units, "-o", "dry"])
    assert dry.stderr.count("--air-lto-own=") == len(units) and not (work / "dry").exists()
    for bad in ("0", "33", "-2", "abc", "", "2x", "99999999"):
        p = run([*base, "--air-thin-jobs=" + bad, *units], 1)
        assert "requires a count from 1 to 32" in p.stderr
    for extra in (["-fno-lto", *units], ["-flto=full", *units], ["-c", units[0]]):
        p = run([*base, "--air-thin-jobs=2", *extra], 1)
        assert "requires a -flto=thin executable link" in p.stderr
