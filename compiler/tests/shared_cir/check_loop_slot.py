#!/usr/bin/env python3
"""Check real C23/AIR and HolyC native loop bindings, values and opt-out."""
import argparse
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile

BODY = r'''
S Advance(S start,S stop,S delta) {
  S cursor=start;
  while (cursor<stop) cursor=cursor+delta;
  return (cursor^37)+cursor;
}
S AdvanceTwice(S start,S stop,S delta) {
  S cursor=start;
  while (cursor<stop) cursor=cursor+(cursor&3)+delta;
  return (cursor^37)+cursor;
}
S BreakEarly(S start,S stop,S delta) {
  S cursor=start;
  while (cursor<stop) {
    if (cursor==7) break;
    cursor=cursor+delta;
  }
  return (cursor^37)+cursor;
}
S Addressed(S start,S stop,S delta) {
  S cursor=start;
  S *ref=&cursor;
  while (*ref<stop) *ref=*ref+delta;
  return (cursor^37)+cursor;
}
S UnsignedHome(S start,S stop,S delta) {
  W cursor=start+16;
  while (cursor<stop+16) cursor=cursor+delta;
  return (cursor^37)+cursor;
}
S AfterWrite(S start,S stop,S delta) {
  S cursor=start, second=0;
  while (cursor<stop) { cursor=cursor+delta; second=cursor; }
  return cursor+second;
}
S NonCarriedUpdate(S start,S stop,S delta) {
  S cursor=start;
  while (cursor<stop) cursor=stop;
  return (cursor^37)+cursor;
}
S DeadOut(S start,S stop,S delta) {
  S cursor=start;
  while (cursor<stop) cursor=cursor+delta;
  return stop;
}
S loop_effects;
NI S Bump(S v,S step) { loop_effects=loop_effects+1; return v+step; }
S CallLoop(S start,S stop,S delta) {
  S cursor=start;
  loop_effects=0;
  while (cursor<stop) cursor=Bump(cursor,delta);
  return (cursor^37)+cursor+3*loop_effects;
}
'''
C_ONLY = r'''
S VolatileLoop(S start,S stop,S delta) {
  volatile S cursor=start;
  while (cursor<stop) cursor=cursor+delta;
  return (cursor^37)+cursor;
}
__attribute__((ms_abi)) S WrongAbi(S start,S stop,S delta) {
  S cursor=start;
  while (cursor<stop) cursor=cursor+delta;
  return cursor;
}
'''
NAMES = ('Advance', 'AdvanceTwice', 'BreakEarly', 'Addressed', 'UnsignedHome', 'AfterWrite',
         'NonCarriedUpdate', 'DeadOut', 'CallLoop')
ARGS = 'x,y,d,'+','.join(f'{name}(x,y,d)' for name in NAMES)
LOOPS = 'for(x=-5;x<=8;x++) for(y=-8;y<=12;y++) for(d=1;d<=4;d++) '
C_SRC = ('#include <stdio.h>\ntypedef long S; typedef unsigned long W;\n' +
         BODY.replace('NI ', '__attribute__((noinline)) ')+C_ONLY+
         'int main(void) { S x,y,d;\n'+LOOPS+
         f'printf("row:{" ".join(["%ld"]*(len(NAMES)+3))}\\n",{ARGS}); return 0; }}\n')
HC_SRC = (re.sub(r'\b[SW]\b', lambda m: {'S':'I64','W':'U64i'}[m[0]], BODY.replace('NI ', ''))+
          'U0 Check() { I64 x,y,d;\n'+LOOPS+
          f'"row:{" ".join(["%d"]*(len(NAMES)+3))}\\n",{ARGS}; }}\nCheck;\nExitAiwnios(0);\n')
TRACE = re.compile(r'^shared-cir-loop: (C23|HolyC) (\w+) stores=2 reads=(\d+)$', re.M)


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def oracle():
    for x in range(-5,9):
        for y in range(-8,13):
            for d in range(1,5):
                p=q=b=x
                while p<y:
                    p+=d
                while q<y:
                    q+=(q&3)+d
                while b<y and b!=7:
                    b+=d
                u=p+16
                z=max(x,y)
                vals = (x,y,d,(p^37)+p,(q^37)+q,(b^37)+b,(p^37)+p,
                        (u^37)+u,p+(p if x<y else 0),(z^37)+z,y,(p^37)+p+3*((p-x)//d))
                yield 'row:'+' '.join(str(v) for v in vals)


def run(cmd, work, env):
    p = sp.run(cmd, cwd=work, env=env, text=True, capture_output=True, timeout=60)
    require(p.returncode == 0, f'{cmd}: {p.returncode}\n{p.stderr[-3600:]}\n{p.stdout[-800:]}')
    return p


def traces(s, lang, active=True):
    got=TRACE.findall(s)
    require(s.count('shared-cir-loop:')==len(got), f'{lang}: malformed trace')
    want=[(lang,'Advance','4'),(lang,'AdvanceTwice','5')] if active else []
    require(sorted(got)==sorted(want),f'{lang}: expected {want}, got {got}\n{s[-2400:]}')


def check_rows(s):
    got=[row for row in s.splitlines() if row.startswith('row:')]
    want=list(oracle())
    first=next(((a,b) for a,b in zip(got,want) if a!=b),None)
    require(got==want,f'{len(got)}/{len(want)} rows; first mismatch {first}')


def main(ns):
    env=dict(os.environ, AIWN_SHARED_CIR_LOOP_TRACE='1', SDL_VIDEODRIVER='dummy',
             SDL_AUDIODRIVER='dummy', AIWN_TIERED_JIT='0', AIWN_VERIFY_CODE='1')
    with tempfile.TemporaryDirectory(prefix='shared-live-loop-',dir=ns.drive) as where:
        work=Path(where)
        c=work/'Loop.c';c.write_text(C_SRC)
        hc=work/'Loop.HC';hc.write_text(HC_SRC)
        jit=run([ns.aircc,'-std=holyc','--jit',hc],work,env)
        traces(jit.stderr,'HolyC',not ns.disabled);check_rows(jit.stdout)
        for opt in ('-O0','-O2'):
            exe=work/opt[1:]
            built=run([ns.aircc,'-std=c23',opt,c,'-o',exe],work,env)
            traces(built.stderr,'C23',not ns.disabled);check_rows(run([exe],work,env).stdout)
        dbg=run([ns.aircc,'-std=c23','-O0','-g','-S',c,'-o',work/'debug.s'],work,env)
        traces(dbg.stderr,'C23',False)
    print('1,176 loop oracle rows in each native frontend; zero/one/many trips, exact bindings and fallbacks')


if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('--aircc',type=lambda s:Path(s).resolve(),required=True)
    ap.add_argument('--drive',type=lambda s:Path(s).resolve(),required=True)
    ap.add_argument('--disabled',action='store_true')
    main(ap.parse_args())
