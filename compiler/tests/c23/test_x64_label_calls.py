#!/usr/bin/env python3
"""Labels are not instruction clobbers; real even empty asm still is."""
import argparse
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile

p = argparse.ArgumentParser()
p.add_argument("--cc", required=True)
p.add_argument("--baseline")
args = p.parse_args()

source = r'''
#include <stdint.h>
extern uint64_t probe3(volatile uint64_t *, uint64_t, uint64_t);
extern uint64_t probe8(volatile uint64_t *, uint64_t, uint64_t, uint64_t,
                       uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*probe_ptr)(volatile uint64_t *, uint64_t, uint64_t);
uint64_t dispatch(unsigned which, uint64_t seed, volatile uint64_t *cell, probe_ptr ptr) {
  static const void *const labels[] = {&&direct, &&stack, &&indirect};
#ifdef REAL_ASM
  __asm__ volatile("" ::: "memory", "cc");
#endif
  uint64_t keep = *cell;
  if (which >= 3) return keep;
  goto *labels[which];
direct: {
#ifdef STACK_ONLY
  uint64_t r = probe8(cell, seed+1, seed+2, seed+3, seed+4, seed+5, seed+6, seed+7);
#else
  uint64_t r = probe3(cell, seed*3+9, seed^keep);
#endif
  return (keep ^ r) + *cell;
}
stack: {
  uint64_t r = probe8(cell, seed+1, seed+2, seed+3, seed+4, seed+5, seed+6, seed+7);
  return (keep ^ r) + *cell;
}
indirect: {
#ifdef STACK_ONLY
  uint64_t r = probe8(cell, seed+1, seed+2, seed+3, seed+4, seed+5, seed+6, seed+7);
#else
  uint64_t r = ptr(cell, seed*5+13, seed+keep);
#endif
  return (keep ^ r) + *cell;
}
}
'''

harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t (*probe_ptr)(volatile uint64_t *, uint64_t, uint64_t);
uint64_t dispatch(unsigned, uint64_t, volatile uint64_t *, probe_ptr);
static unsigned count;
uint64_t probe3(volatile uint64_t *p, uint64_t a, uint64_t b) {
  ++count; *p += a ^ b; return a*17 + b*23;
}
static uint64_t probe_other(volatile uint64_t *p, uint64_t a, uint64_t b) {
  ++count; *p ^= a+b; return a*29 + b*31;
}
uint64_t probe8(volatile uint64_t *p, uint64_t a, uint64_t b, uint64_t c,
                uint64_t d, uint64_t e, uint64_t f, uint64_t g) {
  ++count;
  *p += a - b + c - d + e - f + g;
  return a + b*3 + c*5 + d*7 + e*11 + f*13 + g*17;
}
int main(void) {
  uint64_t checksum=0;
  for (uint64_t i=0; i<128; ++i) for (unsigned arm=0; arm<4; ++arm) {
    uint64_t seed=(i+1)*UINT64_C(0xe7037ed1a0b428db), before=seed*47+31, after=before, r=0;
    switch (arm) {
      case 0:
#ifndef STACK_ONLY
        r=probe3(&after,seed*3+9,seed^before); break;
#endif
      case 1:
        r=probe8(&after,seed+1,seed+2,seed+3,seed+4,seed+5,seed+6,seed+7); break;
      case 2:
#ifdef STACK_ONLY
        r=probe8(&after,seed+1,seed+2,seed+3,seed+4,seed+5,seed+6,seed+7); break;
#else
        r=probe_other(&after,seed*5+13,seed+before); break;
#endif
      default: break;
    }
    count=0;
    volatile uint64_t cell=before;
    uint64_t got=dispatch(arm,seed,&cell,probe_other);
    assert(count==(arm<3) && cell==after);
    assert(got==(arm<3? (before^r)+after : before));
    checksum ^= got;
  }
  printf("%llu\n",(unsigned long long)checksum);
}
'''


def run(cmd):
    return sp.check_output(cmd, stderr=sp.STDOUT, text=True, timeout=30)


def size(binary):
    table = run(["nm", "-S", binary])
    match = re.search(r"^\w+ (\w+) T dispatch$",table,re.M)
    assert match,table
    return int(match[1],16)

with tempfile.TemporaryDirectory(prefix="air-c23-label-calls-") as temp:
    work=Path(temp)
    src, host=work/"dispatch.c",work/"host.c"
    src.write_text(source)
    host.write_text(harness)
    outs={}
    for variant, defs in (("labels", []), ("real-asm", ["-DREAL_ASM"]),
                          ("stack-only", ["-DSTACK_ONLY"])):
        obj=work/(variant+".o")
        exe=work/variant
        run([args.cc,"-O2","-std=gnu11","-c",*defs,src,"-o",obj])
        run([os.environ.get("HOST_CC","gcc"),"-O2",*defs,host,obj,"-o",exe])
        outs[variant]=(obj,run([exe]).strip(),size(obj))
        if args.baseline:
            old=work/(variant+"-old.o")
            run([args.baseline,"-O2","-std=gnu11","-c",*defs,src,"-o",old])
            if variant=="labels":
                assert size(obj)<size(old),(size(obj),size(old))
            else:
                assert obj.read_bytes()==old.read_bytes(),variant
    labels, raw=outs["labels"],outs["real-asm"]
    assert labels[1]==raw[1] and labels[2]<raw[2],(labels,raw)
    print(f"Computed goto + direct/indirect and eight-arg calls: {labels[1]}, {labels[2]} B label-only vs {raw[2]} B with true raw asm")
