#!/usr/bin/env python3
"""Generate bounded arithmetic loops and compare Linux x64 native object code.

Example: python3 tests/c23/fuzz_autovec.py --aircc build/aircc --seed 0x4559
         --files 32 --per-file 6 --native --out /tmp/air-autovec-seed-4559

Requires GCC, Clang and GNU objdump. Use a fresh output directory per run;
--generate-only writes C files without building. The per-arm JSON report is
an exact output comparison, not a timing or comprehensive legality claim.
"""
import argparse, collections, ctypes as C, hashlib, json, os, random, re, shutil, subprocess as S
from pathlib import Path

T={8:'unsigned char',16:'unsigned short',32:'unsigned int',64:'unsigned long long'}
U={8:C.c_uint8,16:C.c_uint16,32:C.c_uint32,64:C.c_uint64}
FAMILIES=('poly','pair','cast','shift','cond','key_any','key_all','addred','xorred','first','recurrence','volatile','stride','signedmin','fused','constbound')

def make(r,j,which):
    d,s=r.choice((8,16,32,64)),r.choice((8,16,32,64))
    if which not in ('cast','fused'): d=s
    name=f'k{j:04d}_{which}'
    st=T[s].replace('unsigned ','signed ') if which=='signedmin' else T[s]
    c=r.choice([0,1,3,7,17,255,257,65535,65537,r.getrandbits(16)])
    c2=r.choice([1,5,13,31,73,r.randrange(1,1000,2)])
    h=r.randrange(1,s)
    # The explicit ULL casts keep intermediates modulo 2^64, even where int
    # promotions would make unsigned short multiplication overflow signed int.
    a,b='(unsigned long long)a[i]','(unsigned long long)b[i]'
    t=r.choice(['+','^','-','|','&'])
    pr=r.choice(['<','>','<=','>=','!=','=='])
    cmp=r.choice(['==','!='])
    rhs={'poly':f'd[i]=({a}*{c2}ull) {t} {c}ull;',
         'pair':f'd[i]={a} {t} {b};',
         'cast':f'd[i]=a[i];','shift':f'd[i]=({a} {r.choice(["<<",">>"])} {h}) {t} {c}u;',
         'cond':f'if(a[i] {pr} b[i]) d[i]=a[i]; else d[i]=b[i];',
         'key_any':f'result |= a[i] {cmp} key;', 'key_all':f'result &= a[i] {cmp} key;',
         'addred':'result += (unsigned)a[i];','xorred':'result ^= (unsigned)a[i];',
         'first':f'if(a[i] {cmp} key) return (unsigned)i;',
         'recurrence':f'd[i]=((unsigned long long)d[i-1]) {t} {a};',
         'volatile':f'((volatile {T[d]}*)d)[i]=a[i];','stride':f'd[i]={a} {t} {b};',
         'signedmin':f'd[i]=(a[i] {pr} b[i])?a[i]:b[i];',
         'fused':f'd[i]=(({a} {t} {b})*{c2}ull) >> {h};',
         'constbound':f'd[i]={a} {t} {c}ull;'}[which]
    step=r.choice((2,3,4)) if which=='stride' else 1
    lo=1 if which=='recurrence' else 0
    lim=str(r.choice((15,16,17,31,32,63,64,127,128))) if which=='constbound' else 'n'
    init='1' if which=='key_all' else '(unsigned)n' if which=='first' else '0'
    proto=f'unsigned {name}({T[d]} *d,const {st} *a,const {st} *b,unsigned long n,unsigned key)'
    return name,d,s,f'{proto}{{unsigned result={init}; for(unsigned long i={lo};i<{lim};i+={step}){{{rhs}}} return result;}}'

def run():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--aircc')
    p.add_argument('--gcc',default='gcc');p.add_argument('--clang',default='clang')
    p.add_argument('--out',required=True,type=Path);p.add_argument('--seed',type=lambda x:int(x,0),default=0x4559)
    p.add_argument('--files',type=int,default=32);p.add_argument('--per-file',type=int,default=6)
    p.add_argument('--native',action='store_true',help='also run AIRcc -march=native')
    p.add_argument('--generate-only',action='store_true');args=p.parse_args()
    if not args.generate_only and not args.aircc: p.error('--aircc required unless --generate-only')
    if args.files<1 or args.per_file<1: p.error('positive file and kernel counts required')
    w=args.out.resolve();w.mkdir(parents=True,exist_ok=False)
    r=random.Random(args.seed); families=[]
    while len(families)<args.files*args.per_file:
        block=list(FAMILIES);r.shuffle(block);families.extend(block)
    fs=[make(r,j,families[j]) for j in range(args.files*args.per_file)]
    units=[]
    for i in range(args.files):
        f=w/f'unit{i:03d}.c';f.write_text('\n'.join(x[3] for x in fs[i*args.per_file:(i+1)*args.per_file])+'\n');units.append(f)
    if args.generate_only:print(w); return
    arms={'gcc':[args.gcc,'-O2','-fno-tree-vectorize'],
          'clang':[args.clang,'-O2','-fno-vectorize','-fno-slp-vectorize']}
    for O in ('2','3'):
        for cpu in (('', 'native') if args.native else ('',)):
            for mode in ('off','on'):
                arms['o'+O+cpu+mode]=[args.aircc,'-O'+O,'-fno-slp-vectorize','--no-air-loop-idioms',
                    '--air-loop-vectorize' if mode=='on' else '--no-air-loop-vectorize']+(['-march=native'] if cpu else [])
    meta={'seed':args.seed,'files':args.files,'kernels':len(fs),'flags':arms,'families':dict(collections.Counter(families[:len(fs)]))}
    libs={}; vec={}; trace={}
    for t,cc in arms.items():
        cc[0]=shutil.which(cc[0]) or cc[0]
        objs=[];regs=set();tr=collections.Counter();dr=w/t;dr.mkdir()
        for u in units:
            o=dr/(u.stem+'.o'); objs.append(o)
            cmd=cc+['-c',str(u),'-o',str(o)]
            proc=S.run(cmd,env=dict(os.environ,AIR_CV_TRACE='1'),stdout=S.PIPE,stderr=S.PIPE,text=True)
            (dr/(u.stem+'.trace')).write_text(proc.stderr)
            if proc.returncode:raise SystemExit(f'{cmd} failed: {proc.stderr}')
            tr.update(re.findall(r'AIR_CV_VEC shape=(\w+)',proc.stderr))
            asm=S.check_output(['objdump','-drw','-M','intel',o],text=True)
            for name,body in re.findall(r'^[0-9a-f]+ <(k\w+)>:\n([\s\S]*?)(?=\n[0-9a-f]+ <|\Z)',asm,re.M):
                if re.search(r'\b(?:xmm|ymm|zmm)\d+\b',body): regs.add(name)
        so=dr/'kernels.so';S.run([args.gcc,'-shared',*objs,'-o',so],check=True)
        libs[t]=C.CDLL(str(so));vec[t]=regs;trace[t]=dict(tr)
    meta['vplan_trace_shapes']=trace
    meta['acquired_simd']={t:sorted(vec[t]-vec[t[:-2]+'off']) for t in arms if t.endswith('on')}
    N=384;checks=collections.Counter();bad=collections.Counter();first={};hashes={t:hashlib.sha256() for t in arms}
    for name,d,s,src in fs:
        calls={t:getattr(L,name) for t,L in libs.items()}
        for f in calls.values(): f.argtypes=[C.c_void_p]*3+[C.c_ulong,C.c_uint32];f.restype=C.c_uint32
        D=U[d]*N;A=U[s]*N
        for off in range(3):
            key=r.choice([0,1,255,257,65535,65537,r.getrandbits(32)])
            a=A(*(r.getrandbits(s) for _ in range(N)));b=A(*(r.getrandbits(s) for _ in range(N)));start=D(*(r.getrandbits(d) for _ in range(N)))
            for z in range(0,N,17):a[z]=key&((1<<s)-1);b[z]=a[z]
            for n in (0,1,7,15,16,17,31,32,33,63,64,65,127,128,129,255,256,257):
                oracle=None
                for t,f in calls.items():
                    dst=D.from_buffer_copy(start)
                    ret=f(C.byref(dst,off*d//8),C.byref(a,off*s//8),C.byref(b,off*s//8),n,key)
                    val=ret.to_bytes(4,'little')+bytes(dst)
                    if oracle is None:oracle=val
                    if val!=oracle:
                        bad[t]+=1
                        if t not in first:first[t]=dict(name=name,n=n,key=key,offset=off)
                    hashes[t].update(val);checks[t]+=1
    meta['states_per_arm']=dict(checks);meta['mismatches']=dict(bad);meta['first_mismatch']=first
    meta['output_sha256']={t:h.hexdigest() for t,h in hashes.items()}
    for t,cc in [('gcc',args.gcc),('clang',args.clang)]:
        meta[t+'_version']=S.check_output([cc,'--version'],text=True).splitlines()[0]
    (w/'results.json').write_text(json.dumps(meta,indent=2)+'\n')
    print(f'{len(units)} files, {len(fs)} kernels, {checks["gcc"]} states/arm; newly SIMD:',{t:len(v) for t,v in meta['acquired_simd'].items()},'mismatches:',dict(bad))
    return bool(bad)
if __name__=='__main__':raise SystemExit(run())
