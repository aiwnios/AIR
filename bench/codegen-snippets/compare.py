#!/usr/bin/env python3
"""Generate, check and compare small C functions using two real C compilers."""
import argparse
import collections
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess as sp
import sys
from generate import emit

def run(*args,cwd,log=None):
    if log is not None:
        with open(log,'w') as out:sp.run(args,cwd=cwd,stdout=out,stderr=sp.STDOUT,check=True)
        return ''
    return sp.check_output(args,cwd=cwd,text=True)

def checker(out,rows):
    s=['#include <inttypes.h>','#include <stdio.h>','#include <stdint.h>','#include <string.h>',
       'typedef uint64_t F(uint64_t,uint64_t,uint64_t,uint32_t*);']
    for z in rows:
        if z.get('type_decl'):s.append(z['type_decl'])
        for prefix in ('','ref_'):
            n=prefix+z['name']
            s.append('extern uint64_t '+n+'('+z['args']+');')
            s.append('static uint64_t call_'+n+'(uint64_t a,uint64_t b,uint64_t c,uint32_t*p){'+z.get('adapter','')+' return '+n+'('+','.join(z['params'])+');}')
    s.append('static struct Pair {const char *name; F *base,*other;} pairs[] = {')
    s.extend('{"%s",call_ref_%s,call_%s},'%(z['name'],z['name'],z['name'])for z in rows)
    s.append('};')
    s.append(r"""
static uint64_t state=3473301;
static uint64_t step(void) {state=state*UINT64_C(6364136223846793005)+UINT64_C(1442695040888963407);return state^(state>>25);}
static uint64_t edge[] = {0,1,2,3,7,8,15,16,31,32,63,64,127,128,255,256,65535,65536,
  UINT32_C(2147483647),UINT32_C(2147483648),UINT32_MAX,UINT64_C(1)<<32,UINT64_MAX>>1,UINT64_C(1)<<63,UINT64_MAX,
  UINT64_C(0xaaaaaaaaaaaaaaaa),UINT64_C(0x5555555555555555)};
int main(void) {
  for(unsigned k=0;k<sizeof pairs/sizeof pairs[0];++k) {
    state=3473301+(uint64_t)k*17;
    uint64_t hash=0;
    for(unsigned t=0;t<CASE_COUNT;++t) {
      unsigned j=(unsigned)(sizeof edge / sizeof edge[0]);uint64_t a=step(),b=step(),c=step();
      if(t<j*j){a=edge[t%j];b=edge[(t/j)%j];c=edge[(t*11+3)%j];}
      else if((t&7)==0)b=a;else if((t&7)==1)c=b;
      struct Buf {uint32_t guard1[8],p[64],guard2[8];} x,y;
      for(unsigned i=0;i<8;i++)x.guard1[i]=x.guard2[i]=UINT32_C(0xba7ef00d)^i;
      for(unsigned i=0;i<64;i++)x.p[i]=(uint32_t)step();
      y=x;uint64_t u=pairs[k].base(a,b,c,x.p),v=pairs[k].other(a,b,c,y.p);
      if(u!=v || memcmp(&x,&y,sizeof x)) {
        fprintf(stderr,"mismatch %s case %u: a=%" PRIx64 " b=%" PRIx64 " c=%" PRIx64 " ref=%" PRIx64 " actual=%" PRIx64 "\n",
          pairs[k].name,t,a,b,c,u,v);return 1;
      }
      hash=hash*33+u+x.p[t&63];
    }
    printf("%s %u %016" PRIx64 "\n",pairs[k].name,CASE_COUNT,hash);
  }return 0;
}
""")
    (out/'oracle.c').write_text('\n'.join(s)+'\n')

def percentile(q,n):return sorted(q)[int((len(q)-1)*n)]

def main():
    a=argparse.ArgumentParser(description=__doc__)
    a.add_argument('--aircc',help='native AIR driver (required unless --generate-only)');a.add_argument('--cc',default='gcc')
    a.add_argument('--out',required=True,type=Path);a.add_argument('--seed',default='0x62617',type=lambda s:int(s,0))
    a.add_argument('--per-pattern',type=int,default=16);a.add_argument('--cases',type=int,default=2048)
    a.add_argument('--signature',choices=['compact','fixed'],default='compact',help='compact omits unused formals; fixed uses a common stress ABI')
    a.add_argument('--air-include',type=Path,help='AIRC23_INCLUDE for an uninstalled/strict-stage compiler')
    a.add_argument('--generate-only',action='store_true')
    args=a.parse_args();out=args.out.resolve();out.mkdir(parents=True,exist_ok=True)
    rows=emit(out,args.seed,args.per_pattern,args.signature);checker(out,rows)
    if args.generate_only:return
    if not args.aircc:a.error('--aircc is required for comparison')
    if platform.system()!='Linux' or platform.machine() not in ('x86_64','amd64'):raise SystemExit('x86-64 Linux and GNU binutils are required for these static metrics')
    if args.cases<1:raise SystemExit('cases must be positive')
    air=shutil.which(args.aircc)or str(Path(args.aircc).resolve());gcc=shutil.which(args.cc)or args.cc
    if args.air_include is not None:
        inc=args.air_include.resolve()
        if not (inc/'stdint.h').is_file():raise SystemExit('invalid AIR resource include directory')
        os.environ['AIRC23_INCLUDE']=str(inc)
    h=lambda p:hashlib.sha256(Path(p).read_bytes()).hexdigest()
    manifest=dict(signature=args.signature,seed=args.seed,per_pattern=args.per_pattern,cases=args.cases,nfunctions=len(rows),source_sha=h(out/'snippets.c'),aircc=air,aircc_sha=h(air),gcc=gcc,
                  gcc_version=run(gcc,'--version',cwd=out).splitlines()[0],objdump_version=run('objdump','--version',cwd=out).splitlines()[0],host=platform.platform(),python=platform.python_version(),
                  air_include=os.environ.get('AIRC23_INCLUDE'),flags='-std=c11 -O2/-O3; default x86-64 ISA, no LTO',results={})
    (out/'names.map').write_text(''.join(z['name']+' ref_'+z['name']+'\n'for z in rows))
    run(gcc,'-std=c11','-O0','-fsanitize=undefined','-fno-sanitize-recover=all','-c','snippets.c','-o','ref.o',cwd=out,log=out/'ref-build.log')
    run('objcopy','--redefine-syms=names.map','ref.o','renamed-ref.o',cwd=out)
    run(gcc,'-std=c11','-O2',f'-DCASE_COUNT={args.cases}','-c','oracle.c','-o','oracle.o',cwd=out)
    for opt in ('O2','O3'):
        for tag,cc in [('gcc',gcc),('air',air)]:
            arm=f'{tag}-{opt}';o=arm+'.o'
            run(cc,'-std=c11','-'+opt,'-c','snippets.c','-o',o,cwd=out,log=out/(arm+'-build.log'))
            run(gcc,'-fsanitize=undefined','oracle.o','renamed-ref.o',o,'-o',arm,cwd=out,log=out/(arm+'-link.log'))
            txt=run(str(out/arm),cwd=out);(out/(arm+'-oracle.log')).write_text(txt)
            assert len(txt.splitlines())==len(rows),arm
            manifest['results'][arm]={'object_sha':h(out/o),'oracle_sha':h(out/(arm+'-oracle.log'))}
            print(arm,len(rows)*args.cases,'return and whole-buffer comparisons passed',flush=True)
    assert len({v['oracle_sha']for v in manifest['results'].values()})==1
    (out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    metrics(rows,out)

def metrics(rows,out):
    names={z['name']for z in rows};data={};asms={}
    for arm in ['air-O2','gcc-O2','air-O3','gcc-O3']:
        obj=arm+'.o';nm=run('nm','-S','--defined-only',obj,cwd=out)
        syms={f[3]:(int(f[0],16),int(f[1],16)) for l in nm.splitlines() if len(f:=l.split())==4 and f[3] in names}
        assert len(syms)==len(names),(arm,len(syms))
        asm=run('objdump','-d','-w','--no-show-raw-insn','-Mintel',obj,cwd=out)
        (out/(arm+'.asm')).write_text(asm)
        instr=[]
        for l in asm.splitlines():
            m=re.match(r'^\s*([0-9a-f]+):\s+([a-z][a-z0-9.]*)\s*(.*?)\s*$',l)
            if m:instr.append((int(m[1],16),m[2],m[3]))
        from bisect import bisect_left
        addrs=[x[0]for x in instr]
        for name,(start,n)in syms.items():
            raw=instr[bisect_left(addrs,start):bisect_left(addrs,start+n)]
            # Exclude in-symbol nop padding from op counts, not byte sizes.
            ins=[x for x in raw if x[1]!='nop' and not(x[1]in ('data16','cs','xchg')and('nop' in x[2]or x[2]=='ax,ax'))]
            stack=sum(1 for _,op,arg in ins if op!='lea'and re.search(r'\[[^\]]*\b(?:rsp|rbp)\b',arg))
            mops=sum(1 for _,op,arg in ins if op!='lea' and '[' in arg)
            data[arm,name]=dict(ins=len(ins),bytes=n,stack=stack,pushpop=sum(op in ('push','pop')for _,op,_ in ins),mem=mops,branch=sum(op.startswith('j')for _,op,_ in ins),calls=sum(op.startswith('call')for _,op,_ in ins),lea=sum(op=='lea'for _,op,_ in ins),mul=sum('mul' in op for _,op,_ in ins),div=sum('div' in op for _,op,_ in ins))
            asms[arm,name]=[f'{pc-start:4x}: {op:<8s} {args}'for pc,op,args in ins]
    fields=list(next(iter(data.values())))
    with (out/'functions.csv').open('w',newline='')as f:
        w=csv.writer(f);w.writerow(['name','family','width','arm',*fields])
        for z in rows:
            for arm in ['air-O2','gcc-O2','air-O3','gcc-O3']:w.writerow([z['name'],z['family'],z['width'],arm,*[data[arm,z['name']][k]for k in fields]])
    groups=collections.defaultdict(list)
    for z in rows:groups[z['family']].append(z)
    result=[]
    for mode in ('O2','O3'):
        for fam,zs in [*groups.items(),('ALL',rows)]:
            aa=[data['air-'+mode,z['name']]for z in zs];gg=[data['gcc-'+mode,z['name']]for z in zs];rec=dict(mode=mode,family=fam,n=len(zs))
            for field in fields:
                rec['air_'+field]=sum(x[field]for x in aa);rec['gcc_'+field]=sum(x[field]for x in gg)
            ds=[a['ins']-g['ins']for a,g in zip(aa,gg)];rec.update(median_excess=statistics.median(ds),p90_excess=percentile(ds,.9),air_more=sum(x>0 for x in ds),equal=sum(x==0 for x in ds),air_fewer=sum(x<0 for x in ds));result.append(rec)
    with (out/'categories.csv').open('w',newline='')as f:
        w=csv.DictWriter(f,fieldnames=list(result[0]));w.writeheader();w.writerows(result)
    ex=out/'examples';ex.mkdir(exist_ok=True)
    for fam,zs in groups.items():
        # Representative upper-middle discrepancy, not the largest outlier.
        zs=sorted(zs,key=lambda z:(data['air-O3',z['name']]['ins']-data['gcc-O3',z['name']]['ins'],z['name']));z=zs[(3*(len(zs)-1))//4]
        lines=['# '+z['name']+' | '+fam,'','```c',z['body'],'```']
        for arm in ('gcc-O3','air-O3'):
            lines+=['','## '+arm, '```asm',*asms[arm,z['name']],'```']
        (ex/(fam+'.md')).write_text('\n'.join(lines)+'\n')
if __name__=='__main__':main()
