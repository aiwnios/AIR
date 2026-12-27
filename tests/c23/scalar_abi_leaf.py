"""Cross-TU ABI and non-observability tests for native one-eightbyte leaf carriers."""
import os,pathlib,re,subprocess as sp,sys,tempfile
cc,host=map(os.path.abspath,sys.argv[1:3])
head=r'''
typedef unsigned long U;
typedef struct {unsigned char v;} B;
typedef struct {unsigned short v;} H;
typedef struct {unsigned v;} I;
typedef struct {U v;} W;
typedef struct {U x,y;} Pair;
typedef struct {double x;} F;
'''
# Compile definitions and callers with opposite compilers in both directions.
defs=r'''
__attribute__((noinline)) B byte(B a,B b){B x; x.v=(unsigned char)((a.v^b.v)+31);return x;}
__attribute__((noinline)) H half(H a,unsigned short b){H x;x.v=(unsigned short)(a.v-b);return x;}
__attribute__((noinline)) I word(I a,I b){I x;x.v=(a.v<<7)^b.v;return x;}
__attribute__((noinline)) W wide(W a,W b){W x;x.v=(a.v<<21)^b.v;return x;}
__attribute__((noinline)) W identity(W a){return a;}
__attribute__((noinline)) U unbox(W a){return a.v;}
__attribute__((noinline)) H box(unsigned short x){H y;y.v=x;return y;}
__attribute__((noinline)) W spilled(U a,U b,U c,U d,U e,U f,W w){w.v^=a+b+c+d+e+f;return w;}
__attribute__((noinline)) Pair two(Pair a){a.x^=a.y;return a;}
__attribute__((noinline)) F floating(F a){a.x+=1.0;return a;}
extern void mutate(U*);
__attribute__((noinline)) W escapes(W a){mutate(&a.v);return a;}
typedef union {U w; unsigned char c[8];} Bytes;
__attribute__((noinline)) Bytes partial(Bytes a){a.c[1]^=37;return a;}
'''
decl=r'''
extern B byte(B,B); extern H half(H,unsigned short);extern I word(I,I);extern W wide(W,W),identity(W);
extern U unbox(W); extern H box(unsigned short);extern W spilled(U,U,U,U,U,U,W),escapes(W);
extern Pair two(Pair);extern F floating(F);typedef union {U w;unsigned char c[8];} Bytes;extern Bytes partial(Bytes);
'''
harness=r'''
extern int printf(const char*,...);
void mutate(U *p){*p=(*p<<13)^(*p>>17);}
int main(void){U h=123;
 for(unsigned i=0;i<8192;i++){
   U j=(h*6364136223846793005UL)^i; B a={(unsigned char)j},b={(unsigned char)(j>>41)};
   H t=half(box((unsigned short)j),(unsigned short)(j>>32));
   I c={(unsigned)h},d={(unsigned)(j>>17)};W w={j},v={h};Pair p={h,j};F f={(double)(i%17)};Bytes bs={.w=j};
   h=unbox(identity(wide(w,v)))^byte(a,b).v^t.v^word(c,d).v;
   h^=spilled(h,j,i,17,23,29,v).v^two(p).x^escapes(w).v^partial(bs).w^(U)floating(f).x;
 } printf("%016lx\n",h);}
'''
with tempfile.TemporaryDirectory() as td:
 d=pathlib.Path(td)
 def run(*cmd):return sp.check_output(cmd,cwd=d,stderr=sp.PIPE,text=True)
 (d/'f.c').write_text(head+defs);(d/'main.c').write_text(head+decl+harness)
 run(host,'-O2','f.c','main.c','-o','oracle');want=run('./oracle')
 for a,b in [(cc,host),(host,cc),(cc,cc)]:
  run(a,'-g','-O3','-fno-omit-frame-pointer','-c','f.c','-o','f.o')
  run(b,'-g','-O3','-fno-omit-frame-pointer','-c','main.c','-o','m.o')
  run(host,'f.o','m.o','-o','run');assert run('./run')==want,(a,b)
 for flags,on in [(('-O3','-g'),True),(('-O3','-g','--no-air-c-direct-scalar-homes'),False),
                  (('-O3','-g','-fasynchronous-unwind-tables'),False)]:
  run(cc,*flags,'-fverbose-asm','-S','f.c','-o','f.s');asm=(d/'f.s').read_text()
  for name in ('byte','half','word','wide','identity','unbox','box'):assert (f'AIR scalar ABI leaf {name}:' in asm)==on,(flags,name)
  for name in ('spilled','two','floating','escapes','partial'):assert f'AIR scalar ABI leaf {name}:' not in asm,(flags,name)
print('cross-TU aggregate ABI checks:',want.strip())
