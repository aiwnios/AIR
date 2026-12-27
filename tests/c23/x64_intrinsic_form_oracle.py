#!/usr/bin/env python3
"""Compare native intrinsic results (including MXCSR flags) to another compiler.

A reference build uses its *own* system immintrin.h. No generated assembly
is used as an oracle. Each wrapper writes to deliberately unaligned storage;
whole-buffer comparisons also catch over-stores.
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile

root=Path(__file__).resolve().parents[2]
def entries(scalar=False):
    gate=()
    for line in (root/'c23/frontend/include'/('airx86scalar.h' if scalar else 'airx86formsintrin.h')).read_text().splitlines():
        if line.startswith('#if defined('):gate=tuple(s.lower().replace('_','.') for s in re.findall(r'defined\(__([A-Z\d_]+)__\)',line))
        if not line.startswith('#define _') or ' __extension__ ({' not in line:continue
        name=line.split('(',1)[0].split()[1]
        args=re.findall(r';\s*([\w ]+?) __air_x\d+=',line);ret=re.search(r';\s*([\w ]+?) __air_xr;',line)[1]
        yield name,ret,args,gate
def run(argv):
    p=sp.run(argv,stdout=sp.PIPE,stderr=sp.PIPE,text=True)
    if p.returncode:raise RuntimeError(' '.join(map(str,argv))+'\n'+p.stdout[-2000:]+p.stderr[-3000:])
    return p.stdout
def wrappers(chunk,sym,alt=False,reductions=False):
    lines=['#include <immintrin.h>']
    if sym=='oracle':
        lines+=['#ifdef __clang__','#define _kunpackb_mask16 _mm512_kunpackb',
            '#define _mm_cvtsi128_si64x _mm_cvtsi128_si64','#define _mm_cvtsi64x_si128 _mm_cvtsi64_si128',
            '#define _kunpackw_mask32 _mm512_kunpackw','#define _kunpackd_mask64 _mm512_kunpackd','#endif']
    for i,(name,ret,types,_) in enumerate(chunk):
        ops=','.join('x'+str(j) for j in range(len(types)))
        lines.append('static __attribute__((noinline)) void w'+str(i)+'(unsigned char *p){')
        for j,t in enumerate(types):lines.append(f'{t} x{j};__builtin_memcpy(&x{j},p+{128*(j+1)},sizeof x{j});')
        # Optional independent Intel FMA213 hardware oracle. Clang 19 can
        # interchange the addend and multiplicand in its optimized maskz
        # scalar memory form. Keep this explicit, not a silently allowed
        # mismatch or a workaround in the compiler under test.
        fma=re.fullmatch(r'_mm_maskz_(f(?:n?madd|n?msub))_(ss|sd)',name)
        red=re.fullmatch(r'_mm512_(mask_)?reduce_(min|max|add|mul)_(pd|ps)',name)
        if reductions and red:
            t='double' if red[3]=='pd' else 'float'; count=8 if t=='double' else 16
            # Intel Intrinsics Guide, REDUCE_{MIN,MAX,ADD,MUL}: combine the
            # corresponding low and high halves, repeatedly, lower operand
            # first. Use SCALAR instructions in the oracle: independent of
            # the candidate's packed expression and either compiler's tree.
            lines.append(f'{t} v[{count}];__builtin_memcpy(v,&x{int(bool(red[1]))},sizeof v);')
            if red[1]:lines.append(f'for(int j=0;j<{count};j++)if(!((x0>>j)&1)) v[j]=0;')
            op=red[2]+('sd' if t=='double' else 'ss')
            lines.append(f'for(int half={count//2};half;half/=2)for(int j=0;j<half;j++) __asm__ volatile ("{op} %1,%0":"+x"(v[j]):"x"(v[j+half]));__builtin_memcpy(p,v,sizeof v[0]);}}')
        elif alt and fma:
            ins='v'+fma[1]+'213'+fma[2]
            lines.append(f'{ret} r=x1; __asm__("kmovw %3,%%k1; {ins} %2,%1,%0%{{%%k1%}}%{{z%}}": "+x"(r): "x"(x2),"m"(x3),"r"((unsigned)x0): "k1");')
            lines.append('__builtin_memcpy(p,&r,sizeof r);}')
        else:lines.append(f'{ret} r={name}({ops});__builtin_memcpy(p,&r,sizeof r);}}')
    lines+=['unsigned '+sym+'(int op,unsigned char*p,unsigned csr){',
            'unsigned out;__asm__ volatile ("ldmxcsr %0"::"m"(csr):"memory");switch(op){']
    lines+=['case %d:w%d(p);break;'%(i,i) for i in range(len(chunk))]
    lines+=['}__asm__ volatile ("stmxcsr %0":"=m"(out)::"memory");return out;}']
    return '\n'.join(lines)
harness=r'''
#include <stdio.h>
#include <stdint.h>
#include <string.h>
extern unsigned ac(int,unsigned char*,unsigned), oracle(int,unsigned char*,unsigned);
static uint64_t next(uint64_t *s){*s^=*s<<13;*s^=*s>>7;return *s^=*s<<17;}
int main(void){
 static _Alignas(64) unsigned char a[1152],b[1152];

 const unsigned char values[]={0,255,170,85};
 unsigned saved;__asm__ volatile("stmxcsr %0":"=m"(saved));
 int fail=0;
 for(unsigned op=0;op<sizeof(which)/sizeof(*which);op++){
   /* The random stream must not depend on parallelism, other features,
      insertion/removal of a wrapper, or the selected shard size. */
   uint64_t state=0x9ceb11947647bd35ull;
   for(const unsigned char *n=(const unsigned char *)which[op];*n;n++)state=(state^*n)*1099511628211ull;
   int bad=0;
   for(unsigned rep=0;rep<12;rep++)for(unsigned rc=0;rc<4;rc++){
     for(int k=0;k<1152;k++)a[k]=(rep<4?values[rep]:(unsigned char)next(&state));
     unsigned off=(rep*5+rc)&15;
     /* Test zeros, sparse/alternating masks, baseline pseudorandom finite
        values, signed zeros, infinities, denormals, and NaN payloads. */
     static const uint32_t f[]={0x80000000,0x7f800000,0xbf800000,0x7f812345,0x3fc00000,0x00000001,0xff800000,0x7fc07890};
     static const uint64_t d[]={0x8000000000000000ull,0x7ff0000000000000ull,0xbff0000000000000ull,0x7ff0000000012345ull,0x3ff8000000000000ull,1ull,0xfff0000000000000ull,0x7ff8000000007890ull};
     if(rep>=8)for(unsigned j=0;j<arity[op];j++)for(unsigned k=0;k<64;k+=8){
       unsigned ix=(rep+j+k/8)&7,base=off+128*(j+1)+k;
       if(fptype[op][j]==1){memcpy(a+base,&f[ix],4);memcpy(a+base+4,&f[(ix+1)&7],4);}
       if(fptype[op][j]==2)memcpy(a+base,&d[ix],8);
     }
     if(rep==11 && !strcmp(which[op],"_mm512_mul_ps")){
       const uint32_t na=0x7feea1dc,nb=0x7ffe72e1;memcpy(a+off+128+16,&na,4);memcpy(a+off+256+16,&nb,4);
     }
     memcpy(b,a,sizeof a);unsigned csr=0x1f80|(rc<<13);
     unsigned af=ac(op,a+off,csr),bf=oracle(op,b+off,csr);
     /* Commutative arithmetic permits either NaN payload if both operands
        are NaNs. Clang may swap the hardware sources. Verify the *precise*
        payload(s), not merely isnan(result), and still check all MXCSR bits,
        canaries, and other lanes. Strict mode preserves the raw disagreement. */
     if(!strict_payload && !strcmp(which[op],"_mm512_mul_ps"))for(unsigned lane=0;lane<16;lane++){
       uint32_t x,y,u,v;unsigned k=off+lane*4;
       memcpy(&x,a+k+128,4);memcpy(&y,a+k+256,4);memcpy(&u,a+k,4);memcpy(&v,b+k,4);
       if(u!=v&&(x&0x7fffffff)>0x7f800000&&(y&0x7fffffff)>0x7f800000&&
          ((u==(x|0x00400000u)&&v==(y|0x00400000u))||(v==(x|0x00400000u)&&u==(y|0x00400000u))))
           memcpy(b+k,&u,4);
     }
     if(af!=bf||memcmp(a,b,off+check[op])||memcmp(a+off+width[op],b+off+width[op],sizeof(a)-off-width[op])){
       if(!bad){int i=0;while(i<width[op]&&a[off+i]==b[off+i])i++;
         printf("%s rep=%u rc=%u byte=%u AIR=%02x ref=%02x MXCSR=%x/%x\n",which[op],rep,rc,i,a[off+i],b[off+i],af,bf);}
       bad=1;
     }
   }
   fail+=bad;
 }
 __asm__ volatile("ldmxcsr %0"::"m"(saved));
 return fail?1:0;
}
'''
def width(t):
    m=re.match(r'__m(?:mask)?(\d+)',t)
    if m:return int(m[1])//8
    if t in ('float','int','unsigned','unsigned int'):return 4
    if 'char' in t:return 1
    if 'short' in t or t in ('_Float16','__bf16'):return 2
    if 'long' in t or t=='double':return 8
    raise ValueError('unknown scalar type: '+t)
def main():
    q=argparse.ArgumentParser(description=__doc__);q.add_argument('--air',required=True);q.add_argument('--ref',required=True)
    q.add_argument('--filter',default='.');q.add_argument('--scalar',action='store_true');q.add_argument('--feature',help='Only test entries gated by this feature (e.g. avx512fp16)');q.add_argument('--limit',type=int);q.add_argument('--tier',default='-O2')
    q.add_argument('--strict-nan-payload',action='store_true',help='Require bit-identical payload even when two input NaNs may legally be selected.');q.add_argument('--chunk',type=int,default=32);q.add_argument('--jobs',type=int,default=2)
    q.add_argument('--intel-reductions',action='store_true',help='Use fixed-order scalar Intel Guide reduction reference for floating reductions.');q.add_argument('--fma213-oracle',action='store_true',help='Use a separate FMA213 hardware expression for eight Clang-disputed operations.');q.add_argument('--compile-only',action='store_true');q.add_argument('--keep',type=Path);args=q.parse_args()
    air=str(Path(args.air).resolve());ref=args.ref;cpu=set(Path('/proc/cpuinfo').read_text().split())
    items=[e for e in entries(args.scalar) if re.search(args.filter,e[0]) and (not args.feature or args.feature in e[3])][:args.limit]
    if not items:raise ValueError('no matching wrappers')
    groups={};skipped=0
    for e in items:
        cpuflag={'avx512vpopcntdq':'avx512_vpopcntdq','avx512vbmi2':'avx512_vbmi2','avx512bitalg':'avx512_bitalg','avx512vnni':'avx512_vnni','avx512bf16':'avx512_bf16','avx512fp16':'avx512_fp16','sse4.1':'sse4_1','sse4.2':'sse4_2','sse3':'pni'}
        if not args.compile_only and any(cpuflag.get(feat,feat) not in cpu for feat in e[3]):
            skipped+=1;continue
        groups.setdefault(e[3],[]).append(e)
    if not groups:raise SystemExit(77)
    jobs=[(g,v[i:i+args.chunk]) for g,v in groups.items() for i in range(0,len(v),args.chunk)]
    def test(inp):
        ix,(g,chunk)=inp
        path=d/str(ix);path.mkdir(parents=True,exist_ok=True)
        for tag,cc in [('ac',air),('oracle',ref)]:
            src=path/(tag+'.c');src.write_text(wrappers(chunk,tag,tag=='oracle' and args.fma213_oracle,tag=='oracle' and args.intel_reductions))
            # GCC provides these 16-bit reduction pseudo-intrinsics for
            # AVX2. Clang places them under AVX512VL/BW; keep AIR at AVX2.
            extra=['-mavx512vl','-mavx512bw'] if tag=='oracle' and 'clang' in ref and g==('avx2',) and any(re.search(r'_reduce_.*ep[ui]16$',x[0]) for x in chunk) else []
            run([cc,args.tier,*['-m'+f for f in g],*extra,'-fno-lto','-c',str(src),'-o',str(path/(tag+'.o'))])
        if args.compile_only:return len(chunk)
        src=path/'test.c'
        def string(t):return '"'+t+'"'
        a=lambda name,x,type='int':'static const '+type+' '+name+'[]={'+','.join(map(str,x))+'};\n'
        # Widening cast intrinsics leave their upper lanes unspecified.
        defined=lambda e:width(e[2][0]) if '_cast' in e[0] and 'to' in e[0] and e[2] and width(e[1])>width(e[2][0]) else width(e[1])
        fields=a('which',map(lambda e:string(e[0]),chunk),'char *const')+a('width',[width(e[1]) for e in chunk])+a('check',[defined(e) for e in chunk])+a('arity',[len(e[2]) for e in chunk])
        fields+='static const unsigned fptype[][8]={'+','.join('{'+','.join('2' if t.endswith('d') and t.startswith('__m') or t=='double' else '1' if re.fullmatch(r'__m(?:128|256|512)',t) or t=='float' else '0' for t in (e[2] or ['']))+'}' for e in chunk)+'};\n'
        src.write_text(fields+f"static const int strict_payload={int(args.strict_nan_payload)};\n"+harness)
        run([ref,str(src),str(path/'ac.o'),str(path/'oracle.o'),'-o',str(path/'test')])
        run([str(path/'test')]);return len(chunk)
    with tempfile.TemporaryDirectory() as td:
        d=Path(td) if args.keep is None else args.keep;count=0;errs=[]
        d.mkdir(exist_ok=True,parents=True)
        invalid=d/'wrong_feature.c'
        invalid.write_text('#include <immintrin.h>\n__m512i f(__m512i a,__m512i b){return _mm512_add_epi8(a,b); }\n')
        p=sp.run([air,'-mavx512f','-D__AVX512BW__=1','-c',str(invalid),'-o',str(d/'wrong.o')],capture_output=True,text=True)
        if p.returncode==0 or 'avx512bw target option' not in p.stderr:
            raise RuntimeError('spoofed BW predefine must not grant BW ISA permission: '+p.stderr)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            futs={pool.submit(test,i):i for i in enumerate(jobs)}
            for fut in concurrent.futures.as_completed(futs):
                try:count+=fut.result()
                except Exception as e:
                    errs.append((futs[fut][0],str(e)));print('FAIL',futs[fut][0],str(e),flush=True)
        scope='compile-only' if args.compile_only else f'{count*48} exact output+MXCSR observations'
        print(f'{count} / {len(items)-skipped} native API wrappers passed; hardware skipped {skipped}; {scope}',flush=True)
        if errs:raise SystemExit(1)
if __name__=='__main__':main()
