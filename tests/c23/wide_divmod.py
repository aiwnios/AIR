"""Check generic 65..128-bit quotient/remainder, private binding and tier vetoes."""
import argparse
import ctypes as C
from pathlib import Path
import random
import subprocess as sp
import tempfile

LABEL = '.text.c23.wide.divmod'
M = (1 << 64) - 1

def run(cmd, **kw):
    p = sp.run(list(map(str, cmd)), capture_output=True, timeout=240, **kw)
    if p.returncode:
        raise RuntimeError(f'{cmd}: {p.returncode}\n{p.stderr.decode()}')
    return p.stdout

def source(widths):
    text = []
    for w in widths:
        for sign, t in [('u', 'unsigned '), ('s', '')]:
            ty = f'{t}_BitInt({w})'
            for k, op in [('q', '/'), ('r', '%')]:
                text.append(f'void {sign}{k}{w}(const {ty} *a,const {ty} *b,{ty} *o)' +
                            '{ *o=*a '+op+' *b; }')
    return '\n'.join(text)+'\n'

def pairs(w, rng, count):
    m = (1 << w) - 1
    bounds = sorted({x&m for n in (0,1,31,32,63,64,w-2,w-1,w)
                     for x in ((1<<n)-1,1<<n,(1<<n)+1)}|{0,m})
    for x in bounds:
        for d in bounds:
            if d: yield x,d
    # Guard the two DIVQ widths at high_n == dlo-1, dlo, dlo+1.
    for d in bounds:
        if 0 < d <= M:
            for hi in (d-1,d,d+1):
                yield (((hi<<64) | M)&m),d
    # An estimate exactly one too high is deliberately likely immediately
    # below a quotient boundary. Probe every possible normalization shift.
    for bit in range(w-64):
        for dl in (0,1,M//2,M,M-1,rng.getrandbits(64)):
            d = (1<<(bit+64)) | dl
            if d>m: continue
            for q in (1,max(1,m//d-1),m//d):
                for delta in (-1,0,1): yield (q*d+delta)&m,d
    for n in range(count):
        x=rng.getrandbits(w); bits=(1,32,63,64,65,w-1,w)[n%7]
        yield x, rng.getrandbits(bits)&m or 1

def verify(obj,host,widths,seed,count):
    lib=obj.with_suffix('.so')
    run([host,'-shared','-nostdlib','-Wl,-z,defs',obj,'-o',lib]); l=C.CDLL(str(lib))
    arr=C.c_uint64*2; a,b,o=arr(),arr(),arr()
    assert all(C.addressof(i)%16==0 for i in (a,b,o))
    rng=random.Random(seed);total=0
    for w in widths:
        m=(1<<w)-1; signbit=1<<(w-1)
        functions=[getattr(l,f'{sg}{op}{w}') for sg in 'us' for op in 'qr']
        for fn in functions: fn.argtypes=[C.c_void_p]*3;fn.restype=None
        for x,y in pairs(w,rng,count):
            assert 0<y<=m
            for idx,fn in enumerate(functions):
                n=(x^signbit)-signbit if idx>=2 else x
                d=(y^signbit)-signbit if idx>=2 else y
                if n==-signbit and d==-1: continue # C signed overflow
                q=abs(n)//abs(d)*(-1 if (n<0)!=(d<0) else 1)
                expected=(n-q*d if idx&1 else q)&m
                a[0],a[1]=x&M,(x>>64)&M;b[0],b[1]=y&M,(y>>64)&M;o[0],o[1]=M-13,M-15
                fn(a,b,o);got=(o[0]|(o[1]<<64))&m
                if got!=expected:raise AssertionError((obj.name,w,idx,hex(x),hex(y),hex(expected),hex(got)))
                total+=1
    return total

def check_param_shadows(cc, host, d):
    # First two register pairs, a wide stack argument, an address escape,
    # second store, partial byte store, volatile and a CFG join. The host
    # translation unit supplies an independent SysV caller and oracle.
    src = d/'value-calls.c'; main = d/'value-main.c'; obj = d/'value-calls.o'
    src.write_text(r"""
typedef unsigned __int128 U; typedef __int128 S;
extern void touch(U *);
U clean(U n,U d){return n/d;}
S signed_r(S n,S d){return n%d;}
U stack_arg(U a,U b,U c,U n,U d){return n/d+a-b+c;}
U escaped(U n,U d){touch(&n);return n/d;}
U twice(U n,U d){U before=n/d;n+=17;return before+n%d;}
U partial(U n,U d){((unsigned char*)&n)[0]=19;return n/d;}
U vol(volatile U n,U d){return n%d;}
U join(U n,U d,int k){if(k)n+=d;return n/d;}
""")
    main.write_text(r"""
typedef unsigned __int128 U;typedef __int128 S;typedef unsigned long long W;
extern U clean(U,U),stack_arg(U,U,U,U,U),escaped(U,U),twice(U,U),partial(U,U),vol(U,U),join(U,U,int);
extern S signed_r(S,S);void touch(U *p){*p^=(U)345<<68;}
static W st=0x9e3779b97f4a7c15ull;static W next(void){st^=st<<13;st^=st>>7;return st^=st<<17;}
int main(void){for(int i=0;i<4096;i++){W hi=next(),lo=next(),dh=next(),dl=next();
 U n=(U)hi<<64|lo,d=(U)(i%3?dh:0)<<64|(dl|1);int k=i&1;
 if(clean(n,d)!=n/d ||stack_arg(3,5,9,n,d)!=n/d+7 ||escaped(n,d)!=(n^((U)345<<68))/d||
  twice(n,d)!=n/d+(n+17)%d ||partial(n,d)!=((n&~(U)255)|19)/d ||vol(n,d)!=n%d||join(n,d,k)!=(k?n+d:n)/d)return 1;
 S x=(S)(n>>1),y=(S)(d>>1); if(!y)y=1;if(i&1)x=-x;if(i&2)y=-y;
 if(signed_r(x,y)!=x%y)return 2;
}return 0;}
""")
    for tag,flags in [('release',[]),('debug',['-g','-fasynchronous-unwind-tables'])]:
        run([cc,'-O3','-ffreestanding','-fintegrated-as',*flags,'-c',src,'-o',obj]);exe=d/('value-'+tag)
        run([host,'-O2',main,obj,'-o',exe]);run([exe]);

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('aircc');p.add_argument('host');p.add_argument('--all-widths',action='store_true');p.add_argument('--out',type=Path);args=p.parse_args()
    cc=str(Path(args.aircc).resolve());total=0
    with tempfile.TemporaryDirectory() as work:
        d=args.out.resolve() if args.out else Path(work); d.mkdir(exist_ok=True,parents=True)
        def compile(src,tag,flags):
            f=d/(tag+'.c');obj=d/(tag+'.o');f.write_text(src)
            run([cc,'-std=c23','-nostdinc','-ffreestanding','-fPIC','-fintegrated-as',*flags,'-c',f,'-o',obj]);return obj
        widths=list(range(65,129)) if args.all_widths else [65,95,96,127,128]
        src=source(widths);o=compile(src,'enabled',['-O3']);assert LABEL in run(['readelf','-SW',o]).decode()
        assert run(['nm','-u',o])==b'';total+=verify(o,args.host,widths,927,256)
        for tag,flags,w,enabled in [('debug',['-O3','-g','-fasynchronous-unwind-tables','-ffunction-sections'],[65,128],True),('aggressive',['-O3-aggressive'],[97,128],True),('o0',['-O0'],[65,128],False),('o1',['-O1'],[65,128],False),('o2',['-O2'],[65,128],False),('veto',['-O3','--no-air-compact-wide-div'],[65,128],False),('fast',['-O3','--air-schedule=fast'],[65,128],False)]:
            obj=compile(source(w),tag,flags);sec=run(['readelf','-SW',obj]).decode();assert (LABEL in sec)==enabled,(tag,sec)
            assert not run(['nm','-u',obj]);total+=verify(obj,args.host,w,414,32)
        no=compile('long add(long a,long b){return a+b;}','unused',['-O3']);assert LABEL not in run(['readelf','-SW',no]).decode()
        collision=compile('void reserved(void) __asm__(".L.c23.wide.divmod");void reserved(void){}\n'+source([128]),'collision',['-O3']);assert LABEL not in run(['readelf','-SW',collision]).decode()
        check_param_shadows(cc,args.host,d)
        print(f'{len(widths)} widths, {total} exact Python-oracle results; tier, symbol and freestanding checks passed')
if __name__=='__main__':main()
