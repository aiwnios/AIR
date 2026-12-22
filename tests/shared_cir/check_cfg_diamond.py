#!/usr/bin/env python3
"""Check real source-CIR diamond adapters against disabled builds and an oracle."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile

TRACE = re.compile(
    r"^shared-cir-cfg: (C23|HolyC) (\w+) block=(\d+) op=(\d+) value=(\d+) "
    r"yes=(\d+) no=(\d+) join=(\d+)$", re.M
)
BODY = """
S SharedDiamond(S x,S y) {
  S z;
  if (x < 0) z = y + 3;
  else z = y - 5;
  return z ^ 11;
}

U UnsignedFallback(U x,U y) {
  U z;
  if (x < 5) z = y + 3;
  else z = y - 5;
  return z ^ 11;
}

S LoopFallback(S x,S y) {
  S i, z=0;
  for (i=0;i<x;i++) z=z+y;
  return z;
}
"""
LOOP = """
  for(x=-8;x<=8;x++)
    for(y=-32;y<=32;y++)
"""
ARGS = "x,y,SharedDiamond(x,y),UnsignedFallback(x+8,y+40),LoopFallback(x,y)"
SOURCE_C = ('#include <stdio.h>\ntypedef long S; typedef unsigned long U;\n' +
            BODY + 'int main(void) { S x, y;\n' + LOOP +
            f'      printf("row:%ld %ld %ld %lu %ld\\n",{ARGS});\n  return 0; }}\n')
SOURCE_HC = (re.sub(r'\b[SU]\b', lambda m: {'S': 'I64', 'U': 'U64'}[m[0]], BODY) +
             'U0 CheckCfg() { I64 x,y;\n' + LOOP +
             f'      "row:%d %d %d %d %d\\n",{ARGS};\n' +
             '}\nCheckCfg;\nFileWrite("diamond.raw",&SharedDiamond,MSize(&SharedDiamond));\nExitAiwnios(0);\n')
ORACLE = [
    f'row:{x} {y} {(y + (3 if x < 0 else -5)) ^ 11} '
    f'{(y + 40 + (3 if x + 8 < 5 else -5)) ^ 11} {max(x, 0) * y}'
    for x in range(-8, 9) for y in range(-32, 33)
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


def check_trace(out, lang, enabled):
    matches = TRACE.findall(out)
    if not enabled:
        require(not matches, f"{lang} disabled build emitted CFG traces: {matches}")
        return
    require(len(matches) == 4 and
            all(src == lang and fn == 'SharedDiamond' for src, fn, *_ in matches),
            f"{lang} expected four SharedDiamond CFG traces, got {matches}")
    exits = {int(b): tuple(map(int, (op, v, y, n, j)))
             for _, _, b, op, v, y, n, j in matches}
    require(exits.keys() == {1, 2, 3, 4}, f"{lang} wrong CFG block IDs: {exits}")
    op, val, yes, no, join = exits[1]
    require((op, val) == (1, 1) and {yes, no, join} == {2, 3, 4},
            f"{lang} wrong CFG branch: {exits}")
    require(exits[yes] == exits[no] == (2, 0, join, 0, join) and
            exits[join] == (3, 2, 0, 0, join), f"{lang} wrong CFG arms/return: {exits}")


def check_output(out):
    rows = [line for line in out.splitlines() if line.startswith('row:')]
    require(rows == ORACLE, f"CFG oracle mismatch: {len(rows)} vs {len(ORACLE)} rows, "
            f"first difference: {next(((a, b) for a, b in zip(rows, ORACLE) if a != b), None)}")


def verify(args, work):
    env = dict(os.environ, AIWN_SHARED_CIR_CFG_TRACE='1', SDL_VIDEODRIVER='dummy',
               SDL_AUDIODRIVER='dummy', AIWN_TIERED_JIT='0')
    source = work / 'cfg_probe.c'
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
        require(re.search(r'^Errs:0\b', boot.stdout, re.M) and (out / 'HCRT2.BIN').is_file(),
                f"{arm} HCRT bootstrap failed: {boot.stdout[-1800:]}")
        (out / 'Cfg.HC').write_text(SOURCE_HC)
        jit = run([aiwn, '-V', '-dFc', 'Cfg.HC'], out, env, 'jit.log')
        check_output(jit.stdout)
        check_trace(jit.stderr, 'HolyC', enabled)
        for opt in ('O0', 'O2'):
            rc = run([aircc, f'-{opt}', '-S', source, '-o', f'{opt}.s'], out, env, f'{opt}.code.log')
            check_trace(rc.stderr, 'C23', enabled)
            rc = run([aircc, f'-{opt}', f'{opt}.s', '-o', opt], out, env, f'{opt}.link.log')
            rc = run([out / opt], out, env, f'{opt}.run.log')
            check_output(rc.stdout)

    files = ('O0.s', 'O2.s', 'diamond.raw', 'HCRT2.BIN', 'HCRT2.DBG.Z')
    for file in files:
        require((work / 'on' / file).read_bytes() == (work / 'off' / file).read_bytes(),
                f"CFG on/off changed {file}")
    print(f'SHARED_CIR_CFG_PASS: {len(ORACLE)} rows x 2 HolyC and 4 AIRcc runs; '
          'four source-CIR exits per enabled compiler; exact on/off native and bootstrap bytes')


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
        with tempfile.TemporaryDirectory(prefix='shared-cir-cfg-') as tmp:
            verify(args, Path(tmp))


if __name__ == '__main__':
    main()
