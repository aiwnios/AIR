"""Existing private-storage proof on framed debug functions with mixed ABI calls."""
from pathlib import Path
import tempfile, subprocess as sp, sys, os, re

cc = Path(sys.argv[1]).resolve()
gcc = sys.argv[2] if len(sys.argv)>2 else "gcc"
unit=r'''
typedef struct { unsigned long v; } W;
extern unsigned long checksum(long,...);
extern unsigned long record(W,long);
extern void touch(W*);
extern void frame_seen(void*);
extern void touch_scalar(unsigned long*);
__attribute__((noinline)) unsigned long mixed(W *input,long k){
    W local=*input;
    unsigned long scalar=local.v+17;
    unsigned long r=checksum(k,scalar);
    r+=record(local,r);
    if(k&1) scalar^=r;
    else scalar+=r;
    return r+scalar;
}
__attribute__((noinline)) unsigned long profit(W *input,long k){
    unsigned long a=input->v+17,b=input->v*3+9;
    unsigned long r=checksum(k,a);
    if(k&1){ a+=record((W){b},r);b^=r+a; }
    else { a^=record((W){b},r);b+=r+a; }
    return checksum(k,a)+a+b;
}
/* Current direct scalar homes also cover profit() above. Keep an actual
 * remaining scoped-only case: an independent observable volatile read
 * vetoes that ABI path without exposing the private scalar locals. */
__attribute__((noinline)) unsigned long profitv(W *input,long k){
    unsigned long seed=*(volatile unsigned long *)&input->v;
    unsigned long a=seed+17,b=seed*3+9;
    unsigned long r=checksum(k,a);
    if(k&1){ a+=record((W){b},r);b^=r+a; }
    else { a^=record((W){b},r);b+=r+a; }
    return checksum(k,a)+a+b;
}
__attribute__((noinline)) unsigned long small(W *input,long k){
    unsigned long a=input->v+17;
    return checksum(k,a)+a;
}
__attribute__((noinline)) unsigned long escape(W *input,long k){
    W local=*input;
    touch(&local);
    unsigned long r=checksum(k,local.v);
    return record(local,r);
}
__attribute__((noinline)) unsigned long vararg(W *input,long k){
    W local=*input;
    return checksum(-1,local)+k;
}
__attribute__((noinline)) unsigned long partial(W *input,long k){
    W local=*input;
    *(unsigned char *)&local.v=(unsigned char)k;
    return record(local,checksum(k,local.v));
}
__attribute__((noinline)) unsigned long volatile_load(W *input,long k){
    W local=*input;
    volatile unsigned long *p=&local.v;
    unsigned long v=*p;
    return record(local,checksum(k,v));
}
__attribute__((noinline)) unsigned long scalar_escape(W *input,long k){
    unsigned long scalar=input->v+7;
    touch_scalar(&scalar);
    return checksum(k,scalar);
}
__attribute__((noinline)) unsigned long introspect(W *input,long k){
    W local=*input;
    frame_seen(__builtin_frame_address(0));
    return record(local,checksum(k,local.v));
}
'''
driver=r'''
#include <stdarg.h>
#include <stdio.h>
typedef struct { unsigned long v; } W;
static unsigned long state=17;
unsigned long checksum(long k,...){
    va_list ap;va_start(ap,k);
    unsigned long v=k==-1?va_arg(ap,W).v:va_arg(ap,unsigned long);
    va_end(ap);
    state=(state^v)*31+(unsigned long)k;
    return state;
}
unsigned long record(W a,long k){return a.v*37+(unsigned long)k;}
void touch(W *a){a->v+=state+3;}
void frame_seen(void *p){if(p)state+=71;}
void touch_scalar(unsigned long *p){*p^=state+13;}
extern unsigned long mixed(W*,long),profit(W*,long),profitv(W*,long),small(W*,long),escape(W*,long),vararg(W*,long);
extern unsigned long partial(W*,long),volatile_load(W*,long),introspect(W*,long),scalar_escape(W*,long);
int main(void){
    W a={11}; unsigned long s=0;
    for(long k=0;k<1024;k++){
        s+=mixed(&a,k);s^=escape(&a,k);s+=profit(&a,k);s^=profitv(&a,k);s^=small(&a,k);
        s+=vararg(&a,k);s^=partial(&a,k);
        s+=volatile_load(&a,k);s^=introspect(&a,k);s+=scalar_escape(&a,k);
        a.v+=s;
    }
    printf("%016lx\n",s);
}
'''
with tempfile.TemporaryDirectory() as td:
    d=Path(td);(d/'unit.c').write_text(unit);(d/'main.c').write_text(driver)
    def run(*cmd):return sp.check_output(cmd,cwd=d,stderr=sp.PIPE,text=True)
    run(gcc,'-O2','unit.c','main.c','-o','gcc');want=run('./gcc')
    for opt in ('-O2','-O3'):
        lowered={}
        raw_snapshots={}
        for on in (False,True):
            e=dict(os.environ);e['AIR_PRIVATE_DEBUG_HOMES_TRIAL']='0'
            if on:e.update(AIR_PRIVATE_DEBUG_HOMES_TRIAL='1',AIR_PRIVATE_DEBUG_HOMES_TRACE='1')
            p=sp.run([str(cc),opt,'-g','-fno-omit-frame-pointer','-fverbose-asm','-S','unit.c','-o','unit.s'],cwd=d,env=e,capture_output=True,text=True)
            assert p.returncode==0,p.stderr
            asm=(d/'unit.s').read_text()
            stats=dict((n,int(v))for n,v in re.findall(r'AIR lowered (\w+): values=(\d+)',asm))
            raw_snapshots[on]=re.findall(r'AIR private record snapshots (\w+): (\d+)',asm)
            print(opt,on,stats,p.stderr.strip(),flush=True)
            lowered[on]=stats
            if on:
                assert raw_snapshots[True]==raw_snapshots[False],(opt,raw_snapshots)
                assert stats['mixed']<=lowered[False]['mixed'] and (
                    stats['mixed']<lowered[False]['mixed'] or
                    stats['volatile_load']<lowered[False]['volatile_load']),(opt,lowered)
                assert stats['introspect']==lowered[False]['introspect'],(opt,lowered)
            run(gcc,'unit.s','main.c','-o','test');assert run('./test')==want
        # Keep the original broad proof test above; separately verify the
        # proposed default, explicit profitability shape, and exact veto.
        artifacts={}
        lengths={}
        for mode in ('0','profit','default'):
            e=dict(os.environ);e.pop('AIR_PRIVATE_DEBUG_HOMES_TRIAL',None)
            if mode!='default':e['AIR_PRIVATE_DEBUG_HOMES_TRIAL']=mode
            e['AIR_PRIVATE_DEBUG_HOMES_TRACE']='1'
            p=sp.run([str(cc),opt,'-g','-fno-omit-frame-pointer','-c','unit.c','-o','unit.o'],cwd=d,env=e,capture_output=True,text=True,check=True)
            artifacts[mode]=(d/'unit.o').read_bytes()
            lengths[mode]={n:int(size,16) for size,n in re.findall(r'^[0-9a-f]+ ([0-9a-f]+) T (\w+)$',run('nm','-S','--defined-only','unit.o'),re.M)}
            if mode=='profit' or (mode=='default' and opt=='-O3'):
                assert re.search(r'private debug profit profitv: calls=\d+ cross_homes=\d+ admit=1',p.stderr),p.stderr
                assert re.search(r'private debug profit volatile_load: calls=2 cross_homes=0 admit=0',p.stderr),p.stderr
                # The original positive now uses the widened direct-scalar path.
                assert 'private debug proof profit:' not in p.stderr,p.stderr
                assert 'private debug proof small:' not in p.stderr,p.stderr
                assert 'private debug proof introspect:' not in p.stderr,p.stderr
            run(gcc,'unit.o','main.c','-o','test');assert run('./test')==want
        assert artifacts['default']==artifacts['profit' if opt=='-O3' else '0']
        assert artifacts['profit']!=artifacts['0'],opt
        assert lengths['profit']['profitv']<lengths['0']['profitv'],(opt,lengths)
        assert lengths['profit']['profit']==lengths['0']['profit'] and lengths['profit']['small']==lengths['0']['small'],(opt,lengths)
    for flags in (['-O1','-g','-fno-omit-frame-pointer'],['-O3','-g0','-fno-omit-frame-pointer'],['-O3','-g','-fno-omit-frame-pointer','-fasynchronous-unwind-tables'],['-O3','-g','-fno-omit-frame-pointer','--no-air-c-direct-scalar-homes']):
        objs=[]
        for mode in ('0','1','profit','default'):
            e=dict(os.environ);e.pop('AIR_PRIVATE_DEBUG_HOMES_TRIAL',None)
            if mode!='default':e['AIR_PRIVATE_DEBUG_HOMES_TRIAL']=mode
            sp.run([str(cc),*flags,'-c','unit.c','-o','unit.o'],cwd=d,env=e,check=True,stderr=sp.PIPE)
            objs.append((d/'unit.o').read_bytes())
        assert all(obj==objs[0] for obj in objs),flags
    print('Private homes trial GCC oracle',want.strip())
