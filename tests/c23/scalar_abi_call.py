"""Cross-TU ABI caller/callee checks for exact single-word result capture."""
import os,pathlib,re,subprocess as sp,sys,tempfile
cc,host=map(os.path.abspath,sys.argv[1:3])
head=r'''
typedef unsigned long U;
typedef struct {unsigned char x;} A;
typedef struct {unsigned short x;} B;
typedef struct {unsigned x;} C;
typedef struct {U x;} D;
typedef struct {double x;} F;
typedef struct {unsigned char v[8];} Bytes;
extern A ma(U);extern B mb(U);extern C mc(U);extern D md(U);
extern F mf(U);extern Bytes mbytes(U);
extern B choose(U,B,D);extern U join(A,B,C,D);extern U stacked(U,U,U,U,U,U,D);extern U absorb(const unsigned char *);
'''
lib=r'''
A ma(U x){return (A){(unsigned char)(x^(x>>31))};} B mb(U x){return (B){(unsigned short)(x+73)};}
C mc(U x){return (C){(unsigned)(x^(x>>33))};} D md(U x){return (D){x*0x100000001b3UL};}
F mf(U x){return (F){(double)(x&1023)};} Bytes mbytes(U x){Bytes z;for(unsigned i=0;i<8;i++)z.v[i]=(unsigned char)(x>>(8*i));return z;}
U join(A a,B b,C c,D d){return a.x+((U)b.x<<21)^((U)c.x<<15)^d.x;}
U stacked(U a,U b,U c,U d,U e,U f,D z){return ((a+b)*(c+d)^(e+f))+z.x;}
U absorb(const unsigned char *p){U r=0;for(unsigned i=0;i<8;i++)r=r*11+p[i];return r;}
'''
unit=r'''
__attribute__((noinline)) B choose(U x,B a,D d){
 U k=x+1; if(k&8){a.x^=(unsigned short)join(ma(x),a,mc(k),d);return a;}
 return mb(k+((U)a.x*d.x));
}
__attribute__((noinline)) U caller(U x,D *out,unsigned n){
 U acc=x+1;for(unsigned i=0;i<n;++i){*out=md(acc);acc+=join(ma(acc),mb(i+x),mc(acc-i),md(out->x));}
 return out->x^acc;
}
__attribute__((noinline)) U stack_arg(U x){U k=x;return stacked(k,x+1,x+2,x+3,x+4,x+5,md(x));}
__attribute__((noinline)) U address(U x){U k=x;return absorb(mbytes(k).v);}
__attribute__((noinline)) U sse(U x){U k=x;return (U)mf(k).x;}
'''
driver=r'''
extern int printf(const char*,...);extern U caller(U,D*,unsigned),stack_arg(U),address(U),sse(U);
int main(void){U h=19;D d={29};for(unsigned i=0;i<8192;i++){
h^=caller(h,&d,i%11);h+=choose(h,(B){(unsigned short)i},d).x;h+=stack_arg(h)^address(h)^sse(h);}printf("%016lx\n",h);}
'''
with tempfile.TemporaryDirectory() as td:
 d=pathlib.Path(td)
 def run(*cmd):return sp.check_output(cmd,cwd=d,stderr=sp.PIPE,text=True)
 for name,src in [('lib',lib),('unit',unit),('driver',driver)]: (d/(name+'.c')).write_text(head+src)
 run(host,'-O2','lib.c','unit.c','driver.c','-o','ref');want=run('./ref')
 run(host,'-O2','-c','driver.c','-o','main.o')
 for ca,cb in ((cc,host),(host,cc),(cc,cc)):
  run(ca,'-O3','-g','-c','lib.c','-o','lib.o')
  run(cb,'-O3','-g','-fverbose-asm','-S','unit.c','-o','u.s')
  asm=(d/'u.s').read_text()
  if cb==cc:
   assert re.search(r'AIR scalar ABI call results caller: [1-9]',asm)
   assert re.search(r'AIR scalar ABI interfaces choose: args=[0-9]+ result=1',asm)
   for n in ('address','sse'):assert f'AIR scalar ABI call results {n}:' not in asm,n
  run(host,'u.s','lib.o','main.o','-o','run');assert run('./run')==want,(ca,cb)
 run(cc,'-O3','-g','--no-air-c-direct-scalar-homes','-fverbose-asm','-S','unit.c','-o','off.s')
 assert 'AIR scalar ABI call results' not in (d/'off.s').read_text()
print('aggregate result snapshots and ABI fallback:',want.strip())
