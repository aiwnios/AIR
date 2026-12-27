"""Private record snapshots: side effects stay at the original read/write point."""
import pathlib,subprocess as sp,sys,tempfile
cc,host=(str(pathlib.Path(x).resolve()) for x in sys.argv[1:3])
head=r'''typedef unsigned long U;typedef struct {U v;} W;
extern void bump(U*);extern void poke(W*,U);extern U take(W,U);extern U many(U,U,U,U,U,U,W);'''
unit=r'''
__attribute__((noinline)) U snap(W *input,W *output,U k){
 W a=*input;poke(input,k);*output=a;return take(a,k)+output->v;
}
__attribute__((noinline)) U chain(W *input,W *output,U k){
 W a=*input,b=a;poke(input,k);*output=b;return take(b,k);
}
static U adjust(W w){U k=w.v;if(k&4)return k+3;return k-1;}
__attribute__((noinline)) U joined(W *input,U k){
 k+=adjust(*input);
 W a;
 do { a=*input; } while(0);
 return take(a,k);
}
static W tagged(U k){W w={k|1};return w;}
__attribute__((noinline)) U field(W *input,U k){
 W a=*input;a.v^=k;poke(input,k);return take(a,a.v)+take(tagged(k),k);
}
__attribute__((noinline)) U field_escape(W *input,U k){
 W a=*input;bump(&a.v);return take(a,k);
}
__attribute__((noinline)) U partial(W *input,U k){
 W a=*input;*(unsigned char *)&a.v=(unsigned char)k;return take(a,k);
}
__attribute__((noinline)) U escaped(W *input,U k){
 W a=*input;poke(&a,k);return take(a,k);
}
__attribute__((noinline)) U across(W *input,U k){
 W a=*input;if(k&1)poke(input,k);return take(a,k);
}
__attribute__((noinline)) U onstack(W *input,U k){
 W a=*input;poke(input,k);return many(k,2,3,4,5,6,a);
}
'''
h=r'''extern int printf(const char *,...);
void bump(U *p){*p+=13;}
void poke(W *p,U k){p->v=(p->v+k)*6364136223846793005UL+1;}
U take(W w,U k){return (w.v^k)+(k>>7);}
U many(U a,U b,U c,U d,U e,U f,W w){return w.v*(a+b+c+d+e+f);}
extern U joined(W*,U),field(W*,U),field_escape(W*,U),partial(W*,U);
extern U snap(W*,W*,U),chain(W*,W*,U),escaped(W*,U),across(W*,U),onstack(W*,U);
int main(void){U x=9;W a={17},b={31};for(unsigned i=0;i<8192;i++){
 W *p=i&1?&a:&b,*q=i&2?p:(p==&a?&b:&a);
 x+=joined(q,x);x+=field(p,x);x^=field_escape(p,x)+partial(q,x);
 x^=snap(p,q,x)+chain(q,p,x-1);x+=escaped(p,x)^across(q,x)^onstack(p,i);
}printf("%016lx\n",x);}
'''
with tempfile.TemporaryDirectory() as td:
 d=pathlib.Path(td)
 def run(*cmd):return sp.check_output(cmd,cwd=d,stderr=sp.PIPE,text=True)
 (d/'f.c').write_text(head+unit);(d/'main.c').write_text(head+h)
 run(host,'-O2','-c','main.c','-o','main.o')
 run(host,'-O2','f.c','main.o','-o','ref');want=run('./ref')
 for flags,on in [(('-O3','-g','-fno-omit-frame-pointer'),True),
                  (('-O3','-g','--no-air-c-direct-scalar-homes'),False),
                  (('-O3','-g','-fasynchronous-unwind-tables'),False)]:
  run(cc,*flags,'-fverbose-asm','-S','f.c','-o','f.s');asm=(d/'f.s').read_text()
  for name in ('snap','chain','field','joined'):assert (f'AIR private record snapshots {name}:' in asm)==on,(name,flags)
  for name in ('escaped','across','onstack','field_escape','partial'):assert f'AIR private record snapshots {name}:' not in asm,(name,flags)
  run(host,'f.s','main.o','-o','run');assert run('./run')==want,flags
print('single-block record snapshot checks:',want.strip())
