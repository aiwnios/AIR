#!/usr/bin/env python3
"""Compare the opt-in source-CIR phi against existing C23 and HolyC lowering."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile

TRACE = re.compile(
    r"^shared-cir-phi: (C23|HolyC) (\w+) block=(\d+) value=(\d+) op=(vset|vget)$", re.M
)
BODY = """
S SharedDiamond(S x,S y) {
  S z;
  if (x < 0) z = y + 3;
  else z = y - 5;
  return z ^ 11;
}

S MissingWrite(S x,S y) {
  S z;
  if (x < 0) z = y + 3;
  else y = y - 5;
  return z ^ 11;
}

S UninitIncoming(S x,S y) {
  S z, q;
  if (x < 0) z = y + 3;
  else z = q - 5;
  return z ^ 11;
}

S PointerRead(S x,S *p) {
  S z;
  if (x < 0) z = *p + 3;
  else z = *p - 5;
  return z ^ 11;
}

NI S ChangeAddressed(S *p) {
  *p = *p + 1;
  return *p;
}

S AddressEscape(S x,S y) {
  S z;
  if (x < 0) z = y + 3;
  else z = y - 5;
  return ChangeAddressed(&z) ^ 11;
}
"""
C_VOLATILE = """
long VolatileJoin(long x,long y) {
  volatile long z;
  if (x < 0) z = y + 3;
  else z = y - 5;
  return z ^ 11;
}
"""
LOOPS = """
  for(x=-8;x<=8;x++)
    for(y=-32;y<=32;y++) {
      p=y;
"""
# The uninitialized alternatives are intentionally compiled but never run.
ARGS = ('x,y,SharedDiamond(x,y),MissingWrite(-1,y),UninitIncoming(-1,y),'
        'PointerRead(x,&p),AddressEscape(x,y)')
SOURCE_C = ('#include <stdio.h>\ntypedef long S;\n' +
            BODY.replace('NI ', '__attribute__((noinline)) ') + C_VOLATILE +
            'int main(void) { S x,y,p;\n' + LOOPS +
            f'      printf("row:%ld %ld %ld %ld %ld %ld %ld\\n",{ARGS});\n' +
            '    }\n'
            '  return VolatileJoin(-1,5)!=3 || VolatileJoin(1,5)!=11;\n}\n')
SOURCE_HC = (re.sub(r'\bS\b', 'I64', BODY.replace('NI ', '')) +
             'U0 CheckPhi() { I64 x,y,p;\n' + LOOPS +
             f'      "row:%d %d %d %d %d %d %d\\n",{ARGS};\n' +
             '    }\n}\nCheckPhi;\n'
             'FileWrite("diamond.raw",&SharedDiamond,MSize(&SharedDiamond));\nExitAiwnios(0);\n')
ORACLE = [
    f'row:{x} {y} {(y + delta) ^ 11} {(y+3)^11} {(y+3)^11} '
    f'{(y + delta) ^ 11} {(y + delta + 1) ^ 11}'
    for x in range(-8, 9) for y in range(-32, 33) for delta in [3 if x < 0 else -5]
]


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def run(args, work, env, log, timeout=100):
    p = sp.run(args, cwd=work, env=env, text=True, capture_output=True, timeout=timeout)
    (work / log).write_text(p.stdout + p.stderr)
    require(p.returncode == 0,
            f"{args} exited {p.returncode}:\n{p.stdout[-1800:]}{p.stderr[-1800:]}")
    return p


def trace(out, lang, enabled):
    rows = TRACE.findall(out)
    require(out.count('shared-cir-phi:') == len(rows), f"{lang} malformed phi trace")
    if not enabled:
        require(not rows, f"{lang} disabled/unsupported path emitted phi traces: {rows}")
        return
    require(len(rows) == 3 and all(src == lang and fn == 'SharedDiamond'
                                 for src, fn, *_ in rows),
            f"{lang} expected three SharedDiamond uses, got {rows}")
    require({(int(v), op) for _,_,_,v,op in rows} == {(1,'vset'), (2,'vset'), (3,'vget')} and
            len({int(b) for _,_,b,_,_ in rows}) == 3, f"{lang} wrong phi bindings: {rows}")


def output(out):
    rows = [line for line in out.splitlines() if line.startswith('row:')]
    require(rows == ORACLE, f"phi oracle mismatch: {len(rows)} vs {len(ORACLE)} rows, "
            f"first difference: {next(((a,b) for a,b in zip(rows,ORACLE) if a!=b),None)}")


def verify(args, work):
    env = dict(os.environ, AIWN_SHARED_CIR_PHI_TRACE='1', SDL_VIDEODRIVER='dummy',
               SDL_AUDIODRIVER='dummy', AIWN_TIERED_JIT='0')
    source = work / 'phi_probe.c'
    source.write_text(SOURCE_C)
    for enabled in (False, True):
        arm = 'on' if enabled else 'off'
        out = work / arm
        out.mkdir()
        shutil.copytree(args.source_dir / 'Src', out / 'Src')
        for folder in ('Doc', 'God'):
            (out / folder).symlink_to(args.source_dir / folder)
        aiwn = args.aiwn_on if enabled else args.aiwn_off
        aircc = args.aircc_on if enabled else args.aircc_off
        sp.run(["sh", args.source_dir / "scripts/stage-holyc-asm.sh", args.source_dir, out], check=True)
        boot = run([aiwn, '-db'], out, env, 'boot.log')
        require('Errs:0' in boot.stdout and (out / 'HCRT2.BIN').stat().st_size > 0,
                f"{arm} failed bootstrap: {boot.stdout[-1800:]}")
        (out / 'Phi.HC').write_text(SOURCE_HC)
        jit = run([aiwn, '-V', '-dFc', 'Phi.HC'], out, env, 'jit.log')
        output(jit.stdout)
        trace(jit.stderr, 'HolyC', enabled)
        for opt in ('O0', 'O2'):
            rc = run([aircc, f'-{opt}', '-S', source, '-o', f'{opt}.s'], out, env, f'{opt}.code.log')
            trace(rc.stderr, 'C23', enabled)
            rc = run([aircc, f'-{opt}', f'{opt}.s', '-o', opt], out, env, f'{opt}.link.log')
            rc = run([out / opt], out, env, f'{opt}.run.log')
            output(rc.stdout)
        debug = run([aircc, '-O0', '-g', '-S', source, '-o', 'debug.s'], out, env, 'debug.code.log')
        trace(debug.stderr, 'C23', False)

    for name in ('HCRT2.BIN', 'HCRT2.DBG.Z', 'debug.s'):
        require((work / 'on' / name).read_bytes() == (work / 'off' / name).read_bytes(),
                f"option unexpectedly changed {name}")
    # Ensure it is not just a trace over an unchanged lowering in both frontends.
    for name in ('O0.s', 'diamond.raw'):
        require((work / 'on' / name).read_bytes() != (work / 'off' / name).read_bytes(),
                f"option failed to change {name}")
    print(f'SHARED_CIR_PHI_PASS: {len(ORACLE)} rows x 2 HolyC and 4 AIRcc runs; '
          'two live incoming writes and one live join read per enabled compiler')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('aircc-on', 'aircc-off', 'aiwn-on', 'aiwn-off', 'source-dir'):
        parser.add_argument('--'+name, type=lambda s: Path(s).resolve(strict=True), required=True)
    parser.add_argument('--artifacts', type=Path)
    args = parser.parse_args()
    if args.artifacts:
        work = args.artifacts.resolve()
        work.mkdir(parents=True, exist_ok=True)
        verify(args, work)
    else:
        with tempfile.TemporaryDirectory(prefix='shared-cir-phi-') as tmp:
            verify(args, Path(tmp))


if __name__ == '__main__':
    main()
