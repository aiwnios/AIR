#!/usr/bin/env python3
"""Run two real native frontends across multi-value, order and refusal cases."""
import argparse
from collections import Counter, defaultdict
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile


TRACE = re.compile(
    r"^shared-cir-phi: (C23|HolyC) (\w+) block=(\d+) value=(\d+) op=(vset|vget)$", re.M
)
BODY = r'''
S Join1(S x,S y) {
  S a;
  if (x<0) a=y+3;
  else a=y-5;
  return (a^11)+x;  // join still reads a distinct, initialized parameter
}
S Join2(S x,S y) {
  S a,b;
  if (x<0) { a=y+3; b=x-2; }
  else { b=y-5; a=x+7; }
  return (a^21)+b*3;
}
S Join3(S x,S y) {
  S a,b,c;
  if (x<0) { b=x; a=y; c=7; }
  else { c=x; b=5; a=9; }
  return a*2+b*3+c;
}
S Join4(S x,S y) {
  S a,b,c,d;
  if (x<0) { a=1; b=2; c=x; d=y; }
  else { d=4; c=3; b=y; a=x; }
  return a+(b^13)+c*d;
}
S OverCap(S x,S y) {
  S a,b,c,d,e;
  if (x<0) { a=1; b=2; c=3; d=4; e=y; }
  else { e=5; d=6; c=7; b=8; a=y; }
  return a+b+c+d+e;
}
S MissingDef(S x,S y) {
  S a,b=17;
  if (x<0) { a=y; b=3; }
  else a=x;
  return a-b;
}
S ReadBefore(S x,S y) {
  S a,b;
  if (x<0) { a=y; b=a+17; }
  else { a=x; b=1; }
  return a+b;
}
S Overwrite(S x,S y) {
  S a,b;
  if (x<0) { a=x; b=x+5; a=y; }
  else { b=3; a=y; }
  return a+b;
}
S RepeatedRead(S x,S y) {
  S a,b;
  if (x<0) { a=y; b=x; }
  else { a=x; b=y; }
  return (a^11)+b+(a^7);
}
S MaxReads(S x,S y) {
  S a,b;
  if (x<0) { a=y; b=x; }
  else { a=x; b=y; }
  return (a+2)+b+(a^3)+(a*5)+(a^7);
}
S TooManyReads(S x,S y) {
  S a,b;
  if (x<0) { a=y; b=x; }
  else { a=x; b=y; }
  return (a+2)+b+(a^3)+(a*5)+(a^7)+a;
}
S JoinSignedWidths(S x,S y) {
  A a;
  B b;
  C c;
  if (x<0) { a=y-96; b=y-32736; c=0-2147483648; }
  else { c=2147483647; b=y+32735; a=y+95; }
  return x+a+b+c;
}
S JoinWideNarrow(S x,S y) {
  A a;
  S u;
  if (x<0) { a=y-96; u=x+4294967296; }
  else { u=y+4294967296; a=y+95; }
  return u+a;
}
S JoinUnsignedWidths(S x,S y) {
  N a;
  O b;
  W c;
  if (x<0) { a=y+255; b=y-1; c=0-1; }
  else { c=4294967294; b=y+65535; a=y+1; }
  return x+a+b+c;
}
S JoinHighU64(S x,S y) {
  Q a;
  if (x<0) a=0x8000000000000001;
  else a=5;
  return x+(a>15)*7;
}
S JoinTruncation(S x,S y) {
  A a;
  B b;
  if (x<0) { a=y+127; b=y-32768; }
  else { b=y+32768; a=y+128; }
  return x+a+b;
}
S NarrowHome(S x,S y) {
  S a;
  W b;
  if (x<0) { a=y; b=3; }
  else { a=x; b=7; }
  return a+b;
}
S SignednessAlias(S x,S y) {
  W b;
  if (x<0) b=0xffffffff;
  else b=y;
  return x+AS_SIGNED32(b);
}
S FloatingArg(S x,F y) {
  S a,b;
  if (x<0) { a=2; b=3; }
  else { a=5; b=7; }
  return a+b;
}
NI S Bump(S v) { return v+4; }
S CallJoin(S x,S y) {
  S a,b;
  if (x<0) { a=Bump(y); b=3; }
  else { a=x; b=1; }
  return a+b;
}
'''
# Direct calls also exercise hosted register arguments on both sides of the join.
FUNS = ('Join1', 'Join2', 'Join3', 'Join4', 'OverCap', 'MissingDef', 'ReadBefore',
        'Overwrite', 'RepeatedRead', 'MaxReads', 'TooManyReads', 'JoinSignedWidths',
        'JoinWideNarrow', 'JoinUnsignedWidths', 'JoinHighU64', 'JoinTruncation',
        'NarrowHome', 'SignednessAlias', 'CallJoin')
ARGS = ','.join(('x', 'y', *(f'{name}(x,y)' for name in FUNS)))
LOOPS = '  for(x=-8;x<=8;x++) for(y=-32;y<=32;y++) '
C_ABI = r'''
__attribute__((ms_abi)) S WrongAbi(S x,S y) {
  S a,b;
  if(x<0) { a=x; b=y; }
  else { a=y; b=x; }
  return a+b;
}
'''
C_SRC = ('#include <stdio.h>\ntypedef long S;\ntypedef unsigned int W;\ntypedef double F;\ntypedef signed char A;\ntypedef short B;\ntypedef int C;\n' +
         'typedef unsigned char N; typedef unsigned short O; typedef unsigned long Q;\n#define AS_SIGNED32(v) (*(int*)&(v))\n' +
         BODY.replace('NI ', '__attribute__((noinline)) ') + C_ABI +
         'int main(void) { S x,y;\n' + LOOPS +
         f'printf("row:{" ".join(["%ld"]*(len(FUNS)+2))}\\n",{ARGS}); return 0; }}\n')
HC_TYPES = {'A':'I8i', 'B':'I16i', 'C':'I32i', 'F':'F64', 'N':'U8i', 'O':'U16i',
            'Q':'U64i', 'S':'I64', 'W':'U32i'}
HC_SRC = (re.sub(r'\b[ABCFNOQSW]\b', lambda m: HC_TYPES[m[0]],
                 BODY.replace('NI ', '').replace('AS_SIGNED32(b)', '(b)(I32i)')) +
          'U0 Check() { I64 x,y;\n' + LOOPS +
          f'"row:{" ".join(["%d"]*(len(FUNS)+2))}\\n",{ARGS}; }}\nCheck;\nExitAiwnios(0);\n')


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def narrow(value, bits):
    # Match the existing native compiler's two's-complement signed conversion.
    return (value + (1 << (bits-1))) % (1 << bits) - (1 << (bits-1))


def oracle():
    rows = []
    for x in range(-8, 9):
        for y in range(-32, 33):
            a, b = (y, x) if x < 0 else (x, y)
            repeated = (a^11)+b+(a^7)
            peak = (a+2)+b+(a^3)+a*5+(a^7)
            if x < 0:
                mixed = x+2*y-96-32736-2147483648
                truncated = x+narrow(y+127,8)+narrow(y-32768,16)
                wide_narrow = x+4294967296+y-96
                unsigned = x+(y+255)%256+(y-1)%65536+4294967295
                high = x+7
                vals = ((y+3)^11, ((y+3)^21)+(x-2)*3, y*2+x*3+7,
                        1+(2^13)+x*y, 10+y, y-3, 2*y+17, y+x+5,
                        repeated, peak, peak+a, mixed, wide_narrow, unsigned, high, truncated, y+3, x-1, y+7)
            else:
                mixed = x+2*y+95+32735+2147483647
                truncated = x+narrow(y+128,8)+narrow(y+32768,16)
                wide_narrow = 2*y+4294967296+95
                unsigned = x+(y+1)%256+(y+65535)%65536+4294967294
                high = x
                vals = ((y-5)^11, ((x+7)^21)+(y-5)*3, 18+15+x,
                        x+(y^13)+12, 26+y, x-17, x+1, y+3,
                        repeated, peak, peak+a, mixed, wide_narrow, unsigned, high, truncated, x+7, x+y, x+1)
            rows.append('row:'+' '.join(str(v) for v in (x, y, vals[0]+x, *vals[1:])))
    return rows


def run(cmd, work, env):
    p = sp.run(cmd, cwd=work, env=env, text=True, capture_output=True, timeout=70)
    require(p.returncode == 0, f'{cmd}: {p.returncode}\n{p.stderr[-2600:]}\n{p.stdout[-800:]}')
    return p


def check_rows(out):
    want = oracle()
    got = [line for line in out.splitlines() if line.startswith('row:')]
    first = next(((a, b) for a, b in zip(got, want) if a != b), None)
    require(got == want, f'row mismatch: saw {len(got)} of {len(want)}, first {first}')


def check_group_trace(out, lang, debug=False):
    rows = TRACE.findall(out)
    require(out.count('shared-cir-phi:') == len(rows), f'{lang}: malformed trace')
    per_name = defaultdict(list)
    for source, name, block, value, op in rows:
        require(source == lang, f'wrong trace emitter {source}')
        per_name[name].append((block, int(value), op))
    expected = {} if debug else {f'Join{n}': (n, n) for n in range(1, 5)}
    if not debug:
        expected.update(RepeatedRead=(2, 3), MaxReads=(2, 5),
                        JoinSignedWidths=(3, 3), JoinWideNarrow=(2, 2),
                        JoinUnsignedWidths=(3, 3), JoinHighU64=(1, 1),
                        JoinTruncation=(2, 2), NarrowHome=(2, 2))
    require(set(expected) == set(per_name), f'{lang}: admitted {dict(per_name)}, expected {expected}')
    for name, (homes, reads) in expected.items():
        vals = per_name[name]
        got = Counter((value, op) for _, value, op in vals)
        wanted = {(1, 'vset'): homes, (2, 'vset'): homes, (3, 'vget'): reads}
        sites = {(block, value) for block, value, _ in vals}
        require(got == wanted and len(sites) == 3 and len({b for b, _ in sites}) == 3,
                f'{lang}: bad role or predecessor bindings: {name} {vals}')


def verify(ns):
    env = dict(os.environ, AIWN_SHARED_CIR_PHI_TRACE='1', SDL_VIDEODRIVER='dummy',
               SDL_AUDIODRIVER='dummy', AIWN_TIERED_JIT='0', AIWN_VERIFY_CODE='1')
    with tempfile.TemporaryDirectory(prefix='shared-live-joins-', dir=ns.drive) as where:
        work = Path(where)
        c, hc = work/'probe.c', work/'Probe.HC'
        c.write_text(C_SRC)
        hc.write_text(HC_SRC)
        test = run([ns.aircc, '-std=holyc', '--jit', hc], work, env)
        check_group_trace(test.stderr, 'HolyC')
        check_rows(test.stdout)
        for opt in ('-O0', '-O2'):
            exe = work/opt.removeprefix('-')
            build = run([ns.aircc, '-std=c23', opt, c, '-o', exe], work, env)
            check_group_trace(build.stderr, 'C23')
            check_rows(run([exe], work, env).stdout)
        dbg = run([ns.aircc, '-std=c23', '-O0', '-g', '-S', c, '-o', work/'debug.s'], work, env)
        check_group_trace(dbg.stderr, 'C23', debug=True)
    print('1,105 oracle rows in each of two C modes and paired HolyC; 1–4 homes, shared repeated reads and refusals traced')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--aircc', required=True, type=lambda s: Path(s).resolve())
    parser.add_argument('--drive', required=True, type=lambda s: Path(s).resolve())
    verify(parser.parse_args())
