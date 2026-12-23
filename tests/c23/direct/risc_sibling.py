"""Cross-target ELF edge and executable contract; GNU cross binutils and QEMU user-mode."""
from pathlib import Path
import shutil
import struct
import subprocess as sp
import sys
import tempfile

cc,arch=sys.argv[1:]; assert arch in ('aarch64','riscv64')
prefix=arch+'-linux-gnu-'
required=['as','ld','readelf','objcopy']
tool={x:shutil.which(prefix+x) for x in required};emu=shutil.which('qemu-'+arch)
if not emu or not all(tool.values()):
    print('requires GNU '+arch+' cross binutils and qemu-'+arch);sys.exit(77)

decl="""
typedef unsigned long U;
extern U left(U,U),right(U,U), ext(U),ext9(U,U,U,U,U,U,U,U,U),vext(U,...);
extern U sum8(U,U,U,U,U,U,U,U);
extern double extf(double,double); extern unsigned raw32(void); extern U *ptrcallee(U *); extern U hold(const U *);
"""
defs={
'left':decl+"""
U direct(U n){return ext(n);}
U *ptrpass(U *p){return ptrcallee(p);}
U left(U n,U a){return n ? right(n-1,a*3+n) : a;}
U self(U n,U a){return n ? self(n-1,a*3+n) : a;}
U swap8(U a,U b,U c,U d,U e,U f,U g,U h){return sum8(h,g,f,e,d,c,b,a);}
U dup8(U a,U b,U c,U d,U e,U f,U g,U h){return sum8(h,h,f,f,b,b,g,g);}
U ninth(U x){return ext9(1,2,3,4,5,6,7,8,x);}
U incoming9(U a,U b,U c,U d,U e,U f,U g,U h,U i){return ext(i);}
U escaped(U x){U local=x+3;return hold(&local);}
U va(U x){return vext(x,13);}
U post(U x){return ext(x)+1;}
double fp(double x){return extf(x,2.0);}
unsigned narrow(U x){return ext(x);}
unsigned compat32(void){return raw32();}
""",
'right':decl+"""
U right(U n,U a){return n ? left(n-1,a*3+n) : a;}
U ext(U a){return a*5+13;}
U *ptrcallee(U *p){return p+1;}
U hold(const U *p){return *p+5;}
U sum8(U a,U b,U c,U d,U e,U f,U g,U h){return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h;}
U ext9(U a,U b,U c,U d,U e,U f,U g,U h,U i){return sum8(a,b,c,d,e,f,g,h)+9*i;}
double extf(double a,double b){return a-b;}
""",
'main':decl+"""
extern U self(U,U),direct(U),swap8(U,U,U,U,U,U,U,U),dup8(U,U,U,U,U,U,U,U),ninth(U),va(U),post(U);
extern U incoming9(U,U,U,U,U,U,U,U,U),escaped(U);
extern double fp(double); extern unsigned narrow(U),compat32(void); extern U *ptrpass(U*);
int check(void){
 U x=7; for(U j=DEPTH;j;j--)x=x*3+j;
 if(self(DEPTH,7)!=x||left(DEPTH,7)!=x||right(DEPTH,7)!=x)return 1;
 if(incoming9(0,0,0,0,0,0,0,0,8)!=53||escaped(9)!=17)return 6;
 if(direct(8)!=53||post(8)!=54||va(8)!=17||ninth(8)!=276)return 2;
 if(swap8(1,2,3,4,5,6,7,8)!=120||dup8(1,2,3,4,5,6,7,8)!=193)return 3;
 U nums[2]={5,7}; if(ptrpass(nums)!=nums+1)return 5;
 if(fp(9.0)!=7.0||narrow(0x100000005ul)!=38||compat32()!=0x80000000u)return 4;
 return 0;
}
"""}
startup=('.text\n.global _start\n_start:\n' + (
  'bl check\nmov x8,#93\nsvc #0\n.global raw32\nraw32:\nmov w0,#0x80000000\nret\n.global vext\nvext:\nadd x0,x0,#9\nret\n' if arch=='aarch64' else
  '.option norelax\ncall check\nli a7,93\necall\n.global raw32\nraw32:\nlui a0,0x80000\nret\n.global vext\nvext:\naddi a0,a0,9\nret\n'))
def run(*a,**kw):return sp.check_output(a,**kw)
def verify(w,mode,caller,callee,tail,obj):
    data=(w/(obj+'.bin')).read_bytes()
    syms=run(tool['readelf'],'-sW',w/(obj+'.o')).decode().splitlines();scope=None
    for line in syms:
        v=line.split()
        if len(v)>=8 and v[3]=='FUNC' and v[-1]==caller:scope=(int(v[1],16),int(v[2],0))
    assert scope,caller
    rels=run(tool['readelf'],'-rW',w/(obj+'.o')).decode().splitlines();matches=[]
    for line in rels:
        v=line.split()
        if len(v)<5 or v[4]!=callee or not v[2].startswith('R_'):continue
        pos=int(v[0],16)
        if scope[0]<=pos<sum(scope):matches.append((pos,v[2]))
    assert len(matches)==1,(mode,caller,callee,matches)
    pos,kind=matches[0]
    if arch=='aarch64':
        words=struct.unpack_from('<I',data,pos)
        assert kind==('R_AARCH64_JUMP26' if tail else 'R_AARCH64_CALL26') and words==(0x14000000 if tail else 0x94000000,),(mode,caller,callee,kind,words)
    else:
        words=struct.unpack_from('<II',data,pos)
        assert kind=='R_RISCV_CALL_PLT' and words==((0x317,0x30067) if tail else (0x97,0x80e7)),(mode,caller,callee,kind,words)
    print(mode,caller,callee,kind,','.join(f'{x:08x}' for x in words),flush=True)

with tempfile.TemporaryDirectory() as td:
    w=Path(td)
    # Compare against this target's GNU assembler independently of AIR's encoder.
    oracle=('.text\n.global typed_oracle\n.type typed_oracle,%function\ntyped_oracle:\n' +
            ('b outside\n' if arch=='aarch64' else '.option norelax\ntail outside\n') +
            '.size typed_oracle,.-typed_oracle\n')
    (w/'gnu.s').write_text(oracle);run(tool['as'],'-o',w/'gnu.o',w/'gnu.s')
    run(tool['objcopy'],'-O','binary','-j','.text',w/'gnu.o',w/'gnu.bin')
    verify(w,'gnu','typed_oracle','outside',True,'gnu')
    (w/'start.s').write_text(startup);run(tool['as'],'-o',w/'start.o',w/'start.s')
    (w/'pad.s').write_text('.text\n.zero 0x102000\n');run(tool['as'],'-o',w/'pad.o',w/'pad.s')
    for name,s in defs.items():(w/(name+'.c')).write_text(s)
    for mode,flags,tco,depth in [('o2',['-O2'],True,250000),('off',['-O2','-fno-optimize-sibling-calls'],False,73),('o0',['-O0'],False,73)]:
        for name in defs:
            run(cc,'--target='+arch+'-linux-gnu','-ffreestanding','-std=gnu11',*flags,'-DDEPTH='+str(depth),'-c',w/(name+'.c'),'-o',w/(name+'.o'))
            run(tool['objcopy'],'-O','binary','-j','.text',w/(name+'.o'),w/(name+'.bin'))
        for src,target,obj in [('left','right','left'),('right','left','right'),('self','self','left'),('direct','ext','left'),('swap8','sum8','left'),('dup8','sum8','left'),('ptrpass','ptrcallee','left')]:
            verify(w,mode,src,target,tco,obj)
        for src,target in [('ninth','ext9'),('va','vext'),('post','ext'),('fp','extf'),('narrow','ext'),('compat32','raw32'),('escaped','hold'),('incoming9','ext')]:
            verify(w,mode,src,target,False,'left')
        # Force far tail on RV64 (out of JAL's +/-1 MiB reach); do not rely on linker relaxation.
        for far in [False,True] if tco else [False]:
            args=[w/(n+'.o') for n in (['start','main','left','pad','right'] if far else ['start','main','left','right'])]
            run(tool['ld'],'--no-relax','-static','-e','_start','-o',w/'a.out',*args)
            run(emu,'-s','262144',w/'a.out')
            print(arch,mode,'far' if far else 'near','QEMU guest stack 256 KiB; depth',depth,'passed',flush=True)
