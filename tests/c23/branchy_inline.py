#!/usr/bin/env python3
"""Bounded pointer-leaf inlining, address-only aggregate paths and return proof."""
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

cc=Path(sys.argv[1]).resolve()
gcc=shutil.which("gcc") or "cc"
flag="--air-inline-branchy"
source=r"""
struct Item { int x; };
union Choice { struct { struct Item items[8]; } nested; unsigned long tag; };
struct Obj { union Choice *p; struct Item nil, reg; volatile int limit; };
static struct Item *select_item(struct Obj *o,int idx) {
    union Choice *p=o->p;
    if (idx>0) {
        struct Item *q=&p->nested.items[idx-1];
        ((void)o,(void)0);
        if (idx>8) return &o->nil;
        else return q;
    } else if (idx==-9) {
        return &o->reg;
    } else {
        idx=-idx;
        if (idx<8) {
            struct Item *r=&p->nested.items[idx];
            return r;
        } else return &o->nil;
    }
}
static struct Item *volatile_lookup(struct Obj *o,int idx) {
    if(idx<o->limit) return &o->nil;
    else return &o->reg;
}
static struct Item *loop_lookup(struct Obj *o,int idx) {
    while(idx>0) idx-=2;
    if(idx==0) return &o->nil;
    else return &o->reg;
}
static __attribute__((noinline)) struct Item *pinned(struct Obj *o,int idx) {
    if(idx>0) return &o->nil;
    else return &o->reg;
}
static struct Item *escape_lookup(struct Obj *o,int idx) {
    int *p=&idx;
    if(*p>0) return &o->nil;
    else return &o->reg;
}
struct Item *lookup(struct Obj *o,int *idx) { return select_item(o,(*idx)++); }
struct Item *vol(struct Obj *o,int idx) { return volatile_lookup(o,idx); }
struct Item *looped(struct Obj *o,int idx) { return loop_lookup(o,idx); }
struct Item *noinl(struct Obj *o,int idx) { return pinned(o,idx); }
struct Item *escape(struct Obj *o,int idx) { return escape_lookup(o,idx); }
int main(void) {
    union Choice p={0};
    struct Obj o={.p=&p,.nil={-99},.reg={-100},.limit=2};
    for(int j=0;j<8;++j) p.nested.items[j].x=100+j;
    for(int i=-12;i<=9;++i) {
       int j=i;
       struct Item *a=lookup(&o,&j);
       if(j!=i+1) return 1;
       struct Item *b=i>8?&o.nil:i>0?&p.nested.items[i-1]:i==-9?&o.reg:i>-8?&p.nested.items[-i]:&o.nil;
       if(a!=b) return 2;
       if(vol(&o,i)!=(i<2?&o.nil:&o.reg)) return 3;
       if(noinl(&o,i)!=(i>0?&o.nil:&o.reg)) return 4;
       if(escape(&o,i)!=(i>0?&o.nil:&o.reg)) return 5;
    }
    return looped(&o,4)!=&o.nil;
}
"""
# Avoid creating a pointer outside the array in a defined test case. Use
# one-past pointer in the non-returned branch, then return the sentinel.
with tempfile.TemporaryDirectory() as d:
    p=Path(d); src=p/"case.c"; src.write_text(source)
    def run(*a):return sp.check_output([str(x) for x in a],text=True)
    ref=p/"ref"; run(gcc,"-O3",src,"-o",ref);run(ref)
    for opts,on in ((["-O3"],False),(["-O2",flag],False),(["-O3",flag,"--no-air-inline-branchy"],False),(["-O3",flag,"-fno-inline"],False),(["-O3",flag],True)):
        ir=p/"case.cir";run(cc,*opts,"--emit-cir","-o",ir,src)
        text=ir.read_text()
        def body(name):
            m=re.search(r"^function @"+name+r"\([^{}]*\{\n(.*?)^\}",text,re.M|re.S)
            assert m,(opts,name,text)
            return m[1]
        assert ("@select_item" not in body("lookup"))==on,(opts,body("lookup"))
        for name,callee in (("vol","volatile_lookup"),("looped","loop_lookup"),("noinl","pinned"),("escape","escape_lookup")):
            assert "@"+callee in body(name),(opts,name,body(name))
        exe=p/"app";run(cc,*opts,src,"-o",exe);run(exe)
        obj=p/"case.o";run(cc,*opts,"-c",src,"-o",obj)
        if opts==["-O3"]: stock=obj.read_bytes()
        if opts==["-O3",flag,"--no-air-inline-branchy"]: assert stock==obj.read_bytes()
print("branchy inline options, direct pointer ABI, address paths and boundary checks passed")
