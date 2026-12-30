"""Private small-record joins: value semantics, GCC ABI and policy controls."""
from pathlib import Path
import subprocess as sp
import sys, tempfile

cc, host = sys.argv[1:3]
common = r"""
typedef unsigned U; typedef unsigned long long Q;
typedef struct { U code, tier, payload; } Row;
typedef struct { Q score; U tag; } Wide;
Row run_row(Row, Row, Row, unsigned);
Wide run_wide(Wide, Wide, Wide, unsigned);
Row side(Row, Row, unsigned);
extern unsigned effect; Row observe(Row);
"""
provider = r"""
/* The returned record is chosen by both a score and a request mask. */
static inline Row route(Row x,Row y,Row alt,unsigned mask) {
    Row preferred=(mask&1)?x:y;
    Row fallback=(mask&1)?y:x;
    Row result=(preferred.code<alt.code)?alt:preferred;
    return (mask&2)&&fallback.tier>result.tier?fallback:result;
}
static inline Wide score(Wide x,Wide y,Wide backup,unsigned mask) {
    Wide preferred=(mask&1)?y:x;
    Wide fallback=(mask&1)?x:y;
    Wide chosen=preferred.score>=backup.score?preferred:backup;
    return (mask&2)&&chosen.tag==0?fallback:chosen;
}
Row run_row(Row a,Row b,Row c,unsigned f){return route(a,b,c,f);}
Wide run_wide(Wide a,Wide b,Wide c,unsigned f){return score(a,b,c,f);}
/* Expressions with calls must not be speculated. */
static inline Row guarded(Row x,Row y,unsigned c){return c?observe(x):observe(y);}
Row side(Row x,Row y,unsigned c){return guarded(x,y,c);}
"""
consumer = r"""
#include <stdio.h>
#include <stdlib.h>
unsigned effect;
Row observe(Row x){effect=effect*31+1; x.payload^=effect;return x;}
static unsigned state=9;
static unsigned nxt(void){state=state*1664525u+1013904223u;return state;}
static int same(Row a,Row b){return a.code==b.code&&a.tier==b.tier&&a.payload==b.payload;}
int main(void){
    Q h=17;
    for(unsigned j=0;j<65536;j++){
        Row a={nxt(),nxt(),nxt()},b={nxt(),nxt(),nxt()},c={nxt(),nxt(),nxt()};
        if(!(j&3)){c.code=a.code;b.tier=c.tier;}
        Wide p={((Q)nxt()<<32)|a.code,nxt()},q={((Q)nxt()<<32)|b.code,nxt()},
             r={((Q)nxt()<<32)|c.code,nxt()};
        if(j&8)r.score=p.score;if(j&16)p.tag=0;
        unsigned mask=nxt();
        const Row *pref=mask&1?&a:&b,*other=mask&1?&b:&a,*best=pref->code<c.code?&c:pref;
        if((mask&2)&&other->tier>best->tier)best=other;
        Row out=run_row(a,b,c,mask);if(!same(*best,out))return 1;
        const Wide *wp=mask&1?&q:&p,*wo=mask&1?&p:&q,*wb=wp->score>=r.score?wp:&r;
        if((mask&2)&&wb->tag==0)wb=wo;
        Wide wr=run_wide(p,q,r,mask);if(wr.score!=wb->score||wr.tag!=wb->tag)return 2;
        unsigned prior=effect;Row expected=mask&1?a:b;
        Row mr=side(a,b,mask&1);expected.payload^=prior*31+1;
        if(effect!=prior*31+1||!same(expected,mr))return 3;
        h=h*33+out.code+wr.score+mr.payload;
    }
    printf("%016llx %u\n",h,effect);
}
"""
negative = r"""
typedef struct __attribute__((packed)){char lead;unsigned x;} Packed;
typedef struct {volatile unsigned x;unsigned y;} Vol;
typedef struct {double x;unsigned y;} Mixed;
typedef struct {unsigned a,b,c,d,e;} Large;
typedef struct {unsigned x;} Small;
static inline Packed pk(Packed a,Packed b,int t){return t?a:b;}
static inline Vol vol(Vol a,Vol b,int t){return t?a:b;}
static inline Mixed fp(Mixed a,Mixed b,int t){return t?a:b;}
static inline Large big(Large a,Large b,int t){return t?a:b;}
extern void use(Small*);
static inline Small esc(Small a,Small b,int t){use(&a); return t?a:b;}
Packed f1(Packed a,Packed b,int t){return pk(a,b,t);} Vol f2(Vol a,Vol b,int t){return vol(a,b,t);}
Mixed f3(Mixed a,Mixed b,int t){return fp(a,b,t);} Large f4(Large a,Large b,int t){return big(a,b,t);}
Small f5(Small a,Small b,int t){return esc(a,b,t);}
"""
def run(*cmd):
    return sp.check_output(cmd,cwd=work)
with tempfile.TemporaryDirectory() as tmp:
    work=Path(tmp)
    (work/'unit.c').write_text(common+provider)
    (work/'check.c').write_text(common+consumer)
    (work/'neg.c').write_text(negative)
    run(host,'-std=gnu11','-O0','-c','check.c','-o','check.o')
    run(host,'-std=gnu11','-O0','unit.c','check.o','-o','oracle')
    oracle=run('./oracle')
    for opts,active in [(['-O3'],True),(['-O3','-g'],False),(['-O2'],False),
            (['-O0'],False),(['-O3','--air-schedule=fast'],False),(['-O3','-fno-inline'],False)]:
        binaries=[]
        for flags in ([],['--air-record-select-inline'],['--no-air-record-select-inline']):
            run(cc,*opts,*flags,'-c','unit.c','-o','unit.o')
            run(host,'unit.o','check.o','-o','app')
            assert run('./app')==oracle,(opts,flags)
            binaries.append((work/'unit.o').read_bytes())
        assert binaries[0]==binaries[1],opts
        assert (binaries[0]!=binaries[2])==active,opts
    neg=[]
    for flag in ['--air-record-select-inline','--no-air-record-select-inline']:
        run(cc,'-O3',flag,'-c','neg.c','-o','neg.o');neg.append((work/'neg.o').read_bytes())
    assert neg[0]==neg[1]
print("196608 checked record selections/effects per arm; policy and negative layout parity passed")
