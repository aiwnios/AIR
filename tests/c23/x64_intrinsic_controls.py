#!/usr/bin/env python3
"""Exercise all legal immediate controls against independent native objects.

Each constant expansion is a separate C entry, not a variable-immediate
instruction; data, mask and MXCSR tests still vary independently at runtime.
"""
from pathlib import Path
import argparse, concurrent.futures, os, re, tempfile
import x64_intrinsic_form_oracle as base
import x64_rounding_instruction_oracle as rounding_ref
import subprocess as sp
def entries(rounding=False,multi=False,mixed=False):
    h=base.root/'c23/frontend/include'/('airx86mixedround.h' if mixed else 'airx86multicontrol.h' if multi else 'airx86rounding.h' if rounding else 'airx86controls.h')
    for l in h.read_text().splitlines():
        if l.startswith('#if defined('):features=tuple(f.lower().replace('_','.') for f in re.findall(r'defined\(__([A-Z\d_]+)__\)',l))
        if not l.startswith('#define _') or ' __extension__ ({' not in l:continue
        n=l.split('(',1)[0].split()[1];rt=re.search(r';\s*([\w ]+?) __air_xr;',l)[1]
        args=re.findall(r';\s*([\w ]+?) __air_x\d+=',l)
        style=''
        if multi:
            sig=l.split(')',1)[0].split('(',1)[1].split(',')
            style=('mant' if 'N' in sig else 'imm')+('sae' if 'R' in sig else '')
            mx=11 if 'N' in sig else int(re.search(r'x86_imm\(\(I\),(\d+)\)',l)[1])
            choices=[(mode<<8)|j for mode in ([4,8] if 'R' in sig else [0]) for j in range(mx+1)]
        elif rounding:
            bits=int(re.search(r'x86_immset\(\(I\),(\d+)\)',l)[1]);choices=[i for i in range(16) if bits>>i&1]
        else:
            mx=int(re.search(r'x86_imm\(\(I\),(\d+)\)',l)[1]);choices=list(range(mx+1))
        yield n,rt,args,features,choices,style
def kernels(e,sym,imm,clang=False,instruction=False):
    name,rt,ts,_,_,style=e
    hdr=['#include <immintrin.h>']
    for i in imm:
        fn=f'static __attribute__((noinline)) void w{i}(unsigned char*p){{'
        for j,t in enumerate(ts):fn+=f'{t} x{j};__builtin_memcpy(&x{j},p+{128*(j+1)},sizeof x{j});'
        # GCC 14 folds VPERM2I128 imm=0x32 to VMOVAPS from the original
        # byte buffer, even though its typed values were acquired by memcpy
        # and the address is not aligned. Keep only the *reference* inputs
        # in registers for this spelling. The hardware result remains exact.
        if sym=='oracle' and not clang and name=='_mm256_permute2x128_si256':
            fn+='__asm__ volatile ("": "+x"(x0), "+x"(x1));'
        # GCC accepts all imm8 for a 4-lane VSHUFPD; Clang only accepts
        # the 4 physically meaningful bits. Use them explicitly in the
        # Clang oracle. AIR and GCC still receive the original imm8.
        value=i&15 if clang and name in ('_mm256_mask_shuffle_pd','_mm256_maskz_shuffle_pd') else i
        custom=rounding_ref.body(name,rt,i) if instruction else None
        if style=='noimm':ivs=[]
        elif style:
            v=value&255
            ivs=([v&3,v>>2] if style.startswith('mant') else [v])+([value>>8] if style.endswith('sae') else [])
        else:ivs=[value]
        fn+=(custom or f'{rt} r={name}('+','.join(['x'+str(j) for j in range(len(ts))]+list(map(str,ivs)))+');')+'__builtin_memcpy(p,&r,sizeof r);}'
        hdr.append(fn)
    hdr+=['static void (*const table[])(unsigned char*)={'+','.join('w'+str(i) for i in imm)+'};',
          'unsigned '+sym+'(int op,unsigned char*p,unsigned csr){unsigned out;__asm__ volatile ("ldmxcsr %0"::"m"(csr):"memory");table[op](p);__asm__ volatile ("stmxcsr %0":"=m"(out)::"memory");return out;}']
    return '\n'.join(hdr)
def test(e,ccs,directory,args):
    n,rt,ts,fs,choices,style=e;mx=max(choices);d=directory/n;d.mkdir(parents=True,exist_ok=True)
    imm=choices if args.all_controls or args.rounding else sorted(set(i for i in choices if (i&255) in (0,1,2,3,7,15,31,63,127,255,(mx&255))))
    for label,cc in zip(('ac','oracle'),ccs):
        src=d/(label+'.c');src.write_text(kernels(e,label,imm,label=='oracle' and args.clang,label=='oracle' and args.rounding and args.instruction_oracle))
        base.run([cc,'-O2','-fno-lto',*(['-ffp-model=strict'] if label=='oracle' and args.clang else []),*['-m'+f for f in fs],'-c',str(src),'-o',str(d/(label+'.o'))])
    if args.compile_only:return len(imm)
    # The common harness seeds each intrinsic/control pair independently,
    # compares canaries and MXCSR, and includes signed zeros/NaNs/denormals.
    fields='static const char*const which[]={'+','.join('"'+n+'['+str(i)+']"' for i in imm)+'};\nstatic const int strict_payload=1;\n'
    for nm,num in [('width',base.width(rt)),('check',base.width(rt)),('arity',len(ts))]:fields+='static const unsigned '+nm+'[]={'+','.join([str(num)]*len(imm))+'};\n'
    fp='{'+','.join('2' if t.endswith('d') else '1' if re.fullmatch(r'__m(?:128|256|512)',t) else '0' for t in ts)+'}'
    fields+='static const unsigned fptype[][8]={'+','.join([fp]*len(imm))+'};\n'
    (d/'run.c').write_text(fields+base.harness)
    base.run([ccs[1],str(d/'run.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);base.run([str(d/'run')])
    return len(imm)
def main():
    q=argparse.ArgumentParser(description=__doc__);q.add_argument('--air',required=True);q.add_argument('--ref',required=True);q.add_argument('--filter',default='.');q.add_argument('--keep',type=Path);q.add_argument('--feature');q.add_argument('--rounding',action='store_true');q.add_argument('--mixed-round',action='store_true');q.add_argument('--multi',action='store_true',help='Test remaining immediates, including mantissa interval/sign and independently selectable SAE.');q.add_argument('--instruction-oracle',action='store_true',help='Use independent masked hardware arithmetic for disputed Clang -O2 outcomes. Raw comparison remains default.');q.add_argument('--all-controls',action='store_true');q.add_argument('--compile-only',action='store_true');q.add_argument('--jobs',type=int,default=3);q.add_argument('--limit',type=int);a=q.parse_args()
    a.rounding=a.rounding or a.mixed_round
    a.clang='clang' in base.run([a.ref,'--version']).lower();ccs=(str(Path(a.air).resolve()),a.ref);cpu=set(Path('/proc/cpuinfo').read_text().split());items=[e for e in entries(a.rounding,a.multi,a.mixed_round) if re.search(a.filter,e[0]) and (not a.feature or a.feature in e[3])][:a.limit];skip=[e for e in items if not a.compile_only and any({'sse4.1':'sse4_1','sse4.2':'sse4_2','sse3':'pni','avx512fp16':'avx512_fp16','avx512vbmi2':'avx512_vbmi2'}.get(f,f) not in cpu for f in e[3])];items=[e for e in items if e not in skip]
    if not items:raise SystemExit(77)
    with tempfile.TemporaryDirectory() as td:
        d=Path(td) if a.keep is None else a.keep.resolve();d.mkdir(exist_ok=True,parents=True)
        # Constant/range rejection is a frontend condition.
        for expr,diagnostic in [('x','integer constant immediate'),('-1','outside [0,255]'),('256','outside [0,255]'),('1.0','integer constant immediate')]:
            src=d/'invalid.c';src.write_text('#include <immintrin.h>\n__m256i f(__m256i a,int x){return _mm256_clmulepi64_epi128(a,a,'+expr+');}')
            r=sp.run([ccs[0],'-mvpclmulqdq','-c',str(src),'-o',str(d/'invalid.o')],capture_output=True,text=True)
            if r.returncode==0 or diagnostic not in r.stderr:raise RuntimeError('invalid control was not diagnosed: '+expr+' '+r.stderr)
        count=total=0;errs=[]
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            futs={pool.submit(test,e,ccs,d,a):e for e in items}
            for f in concurrent.futures.as_completed(futs):
                try:total+=f.result();count+=1
                except Exception as x:errs.append(futs[f][0]);print('FAIL',futs[f][0],x,flush=True)
        print(f'{count}/{len(items)} control APIs; {len(skip)} hardware-ineligible; {total} constant expansions; '+('compile only' if a.compile_only else f'{total*48} hardware observations'),flush=True)
        if errs:raise SystemExit(1)
if __name__=='__main__':main()
