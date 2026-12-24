#!/usr/bin/env python3
"""Exercise the opt-in outgoing SysV GPR preference in graph and scan mode."""
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

CALLER = r"""
typedef unsigned long W;
extern W sink(W,W,W,W);
extern W spill(W,W,W,W,W,W,W);
extern volatile W inputs[5];
extern W (*volatile callee)(W,W,W,W);
W witness(void) {
    W d=inputs[0], c=inputs[1], b=inputs[2], a=inputs[3];
    return 17 + sink(a,b,c,d);
}
W nested(W x) {
    W v=callee(3,5,7,x);
    return 17 + sink(x,2,3,v);
}
W exercise(W x, W count) {
    W y=inputs[0], z=inputs[1];
    W a=x * (y|1), b=z ^ count, c=x / (count|1);
    /* Indirect target, repeated source, and a live-through-call value. */
    W first=callee(b,a,b,c);
    W second=spill(x,y,z,c,a,b,count);
    return first ^ second ^ (a >> (count & 63));
}
"""
HARNESS = r"""
#include <stdio.h>
typedef unsigned long W;
volatile W inputs[5];
W sink(W a,W b,W c,W d) { return a*23 + b*11 + c*5 + d; }
W spill(W a,W b,W c,W d,W e,W f,W g) { return sink(a,b,c,d) + e*17+f*7+g; }
W (*volatile callee)(W,W,W,W)=sink;
W witness(void); W nested(W); W exercise(W,W);
int main(void) {
    W x=0x9e3779b97f4a7c15ul;
    for(W i=1;i<=4096;i++) {
        for(W j=0;j<5;j++) inputs[j]=(x ^ (i*(j+11))) + j;
        x = witness() + nested(i) + exercise(x,i);
        printf("%016lx\n",x);
    }
    return 0;
}
"""

def run(*cmd):
    return sp.check_output(cmd)

def main():
    if platform.system() != 'Linux' or platform.machine() != 'x86_64':
        return 77
    aircc, host = map(str,sys.argv[1:])
    on, off = '--air-call-affinity','--no-air-call-affinity'
    with tempfile.TemporaryDirectory() as td:
        d=pathlib.Path(td)
        wrapper=d/'caller.c'; harness=d/'oracle.c'
        wrapper.write_text(CALLER); harness.write_text(HARNESS)
        run(host,'-O2','-c',harness,'-o',d/'oracle.o')
        def check(cc, flags):
            obj=d/'caller.o'; exe=d/'test'
            run(cc,*flags,'-c',wrapper,'-o',obj)
            run(host,obj,d/'oracle.o','-o',exe)
            return obj.read_bytes(),run(exe)
        _,expected=check(host,['-O2'])
        # The graph/scan differential is about the allocator chosen by
        # --[no-]air-graph-regalloc, not the O3 global-regalloc default.
        for mode in ('--no-air-graph-regalloc','--air-graph-regalloc'):
            flags=['-O3','--no-air-global-regalloc',mode]
            default,actual=check(aircc,flags)
            assert actual == expected
            disabled,actual=check(aircc,[*flags,on,off])
            assert disabled == default and actual == expected
            enabled,actual=check(aircc,[*flags,on])
            assert actual == expected and enabled != default, mode
        # Global allocation includes the preference in its sweep, including
        # calls with an indirect target and inputs that survive another call.
        _,actual=check(aircc,['-O3','--air-global-regalloc'])
        assert actual == expected
    print('Outgoing call affinity: scan, graph and global agree with host for 4096 cases.')
    return 0

if __name__ == '__main__':
    sys.exit(main())
