#!/usr/bin/env python3
"""Native Linux SysV: explicit small-memory lowering, including a real no-libc link."""
import os, re, subprocess as sp, sys, tempfile
from pathlib import Path

sizes=list(range(34))+[63,64,65,127,128,129,130,191,255,256,257]
# The oracle and candidate agree via a third, independent snapshot routine.
# Include per-byte side effects (even for n==0) and check the whole backing
# arrays, not just the destination, for all offsets and directions.
header="""
typedef unsigned char U;
typedef unsigned long Z;
typedef void *(*Copy)(void *,const void *);
typedef void *(*Fill)(void *,int);
"""
wrappers=header
decl=header
for n in sizes:
    for op,short,proto in [('memmove','mv','void *d,const void *s'),('memcpy','cp','void *d,const void *s'),('memset','st','void *d,int s')]:
        fn=f'{short}{n}({proto})'
        decl+=f'void *{fn};\n';wrappers+=f'void *{fn}{{return __builtin_{op}(d,s,{n});}}\n'
for short,ty in [('mv','Copy'),('cp','Copy'),('st','Fill')]:
    decl+=f'static {ty} {short}[] = {{'+','.join(short+str(n) for n in sizes)+'};\n'
decl+='static int sizes[]={'+','.join(map(str,sizes))+'};\n'
wrappers+="""
static int ds,ss,bs;
static void *de(void *p){++ds;return p;}
static const void *se(const void *p){++ss;return p;}
static int by(int x){++bs;return x;}
int once(U *a,U *b){
 if(__builtin_memmove(de(a),se(b),0)!=a)return 1;
 if(__builtin_memset(de(a),by(192),0)!=a)return 2;
 if(__builtin_memcpy(de(a),se(b),0)!=a)return 3;
 if(__builtin_memmove(de(a+1),se(a),31)!=a+1)return 4;
 if(__builtin_memset(de(a),by(0x140),17)!=a)return 5;
 if(__builtin_memcpy(de(a),se(b),129)!=a)return 6;
 return ds!=6||ss!=4||bs!=2;
}
void *dynamic(void *d, const void *s,Z n) {return __builtin_memmove(d,s,n);}
void *dynamic_copy(void *d, const void *s,Z n){return __builtin_memcpy(d,s,n);}
void *dynamic_set(void *d,int val,Z n) {return __builtin_memset(d,val,n);}
int dynamic_cmp(const void *a,const void *b,Z n){return __builtin_memcmp(a,b,n);}
Z dynamic_len(const char *s){return __builtin_strlen(s);}
"""
harness=decl+"""
int once(U *,U *);
void *dynamic(void*,const void*,Z);void *dynamic_copy(void*,const void*,Z);
void *dynamic_set(void*,int,Z);int dynamic_cmp(const void*,const void*,Z);Z dynamic_len(const char*);
static U x[832],y[832],src[832];
static void reset(int salt){
 for(int i=0;i<832;++i)x[i]=y[i]=src[i]=(U)((i*37+i/11+salt)^123);
}
static int same(void){for(int i=0;i<832;++i)if(x[i]!=y[i])return 0;return 1;}
int check(void){
 for(unsigned k=0;k<sizeof sizes/sizeof *sizes;k++){
  int n=sizes[k];
  for(int off=0;off<8;off++){
   for(int step=0;step<9;step++){
    int delta=step==0?0:step==1?1:step==2?-1:step==3?7:step==4?-7:
              step==5?n-1:step==6?1-n:step==7?16:-16;
    int a=266+off,b=a+delta;
    reset(n+off);for(int j=0;j<n;++j)y[b+j]=src[a+j];
    if(mv[k](x+b,x+a)!=x+b||!same())return 11;
   }
   reset(k);int to=off+2,from=(3*off+1)%11;
   for(int j=0;j<n;++j)y[to+j]=src[from+j];
   if(cp[k](x+to,src+from)!=x+to||!same())return 12;
   int vals[]={0,1,-1,256,-513,0x40000080};
   for(unsigned v=0;v<sizeof vals/sizeof *vals;v++){
    reset(n+v);for(int j=0;j<n;++j)y[to+j]=(U)vals[v];
    if(st[k](x+to,vals[v])!=x+to||!same())return 13;
   }
  }
 }
 reset(37);if(once(x,src))return 14;
 reset(7);if(dynamic(x+8,x+1,333)!=x+8)return 15;
 for(int i=0;i<333;i++)y[8+i]=src[1+i];
 if(!same()||dynamic_cmp(x,y,832))return 16;
 if(dynamic_copy(x,src,259)!=x||dynamic_cmp(x,src,259))return 17;
 if(dynamic_set(x+1,-255,99)!=x+1||x[2]!=1||dynamic_len("memory")!=6)return 18;
 return 0;
}
"""
start=""".text
.globl _start
.type _start,@function
_start:
  andq $-16,%rsp
  call check
  movl %eax,%edi
  movl $60,%eax
  syscall
.section .note.GNU-stack,"",@progbits
"""
aggregate="""
struct Big { unsigned char b[513]; };
void assign(struct Big *d,const struct Big*s){*d=*s;}
"""
runtime="""
typedef unsigned char U;typedef unsigned long Z;
void *memmove(void *dst,const void *src,Z n){
 volatile U *d=dst;const volatile U*s=src;
 if((Z)d>(Z)s){while(n){--n;d[n]=s[n];}}else for(Z i=0;i<n;++i)d[i]=s[i];
 return dst;
}
"""
bigtest=aggregate.split('void assign')[0]+"""
void assign(struct Big*,const struct Big*);
static struct Big a,b;
int check(void){
 for(int i=0;i<513;i++)a.b[i]=(unsigned char)(i*137+31);
 assign(&b,&a);
 for(int i=0;i<513;i++)if(b.b[i]!=a.b[i])return 21;
 return 0;
}
"""
plain='extern void *memcpy(void *,const void *,unsigned long);\nvoid *plain(void*d,const void*s){return memcpy(d,s,129);}\n'
inline="""
void cpinline(void *d,const void *s){__builtin_memcpy_inline(d,s,255);}
void setinline(void*d,int v){__builtin_memset_inline(d,v,23);}
"""
def main():
 air,host=sys.argv[1:]
 with tempfile.TemporaryDirectory() as td:
  def run(*cmd,ok=True):
   q=sp.run(cmd,cwd=td,text=True,stdout=sp.PIPE,stderr=sp.PIPE)
   if ok and q.returncode:raise RuntimeError((' '.join(map(str,cmd)),q.returncode,q.stderr))
   return q
  def write(n,s): (Path(td)/n).write_text(s)
  def undef(n):return set(run('nm','-u',n).stdout.split()[1::2])
  def clean(n):assert not undef(n),(n,undef(n))
  for f,s in [('fx.c',wrappers),('h.c',harness),('start.s',start),('plain.c',plain),('agg.c',aggregate),('big.c',bigtest),('rt.c',runtime),('in.c',inline)]:write(f,s)
  def cc(cc_,src,out,*options):
   run(cc_,'-ffreestanding','-fno-builtin','-fno-stack-protector',*options,'-c',src,'-o',out)
  def link(cc_,inputs,out):
   run(cc_,'-nostdlib','-static','-no-pie','-Wl,-e,_start',*inputs,'-o',out)
   clean(out);ph=run('readelf','-l',out).stdout
   assert 'INTERP' not in ph and 'DYNAMIC' not in ph
   run('./'+out)
  run(host,'-c','start.s','-o','start.o')
  # A separate reference compiler builds the harness. Use O0 to avoid helper
  # calls for array copies in the oracle used by the bare executable.
  cc(host,'h.c','h.o','-O0');cc(host,'fx.c','gcc.o','-O2')
  write('oracle_main.c','int check(void);int main(void){return check();}\n')
  run(host,'gcc.o','h.o','oracle_main.c','-o','ref');run('./ref')
  flag='--air-fixed-memory-builtins'
  for opt in ('-O0','-O2'):
   for opts in [[],[flag],[flag,'-mno-sse','-mno-80387']]:
    cc(air,'fx.c','air.o',opt,*opts);clean('air.o')
    link(air,['start.o','air.o','h.o'],'test')
    if opts:
     for sym in ['mv1','mv15','mv31','mv32','cp129','cp255','st17','st127']:
      asm=run('objdump','-d','--disassemble='+sym,'air.o').stdout
      assert ('<'+sym+'>:') in asm and not re.search(r'\bcallq?\s',asm),(sym,asm)
      # CIR_COPY's existing x64 emitter may choose direction with forward
      # branches; fixed copy expansion must not reintroduce a copy loop.
      branches=re.findall(r'^\s*([0-9a-f]+):[^\n]*?\s+j\w*\s+([0-9a-f]+)\s',asm,re.M)
      assert all(int(target,16)>int(pc,16) for pc,target in branches),(sym,branches)
      if not sym.startswith('cp'):assert not branches,(sym,branches)
   cc(air,'fx.c','base.o',opt);cc(air,'fx.c','off.o',opt,flag,'--no-air-fixed-memory-builtins')
   assert (Path(td)/'base.o').read_bytes()==(Path(td)/'off.o').read_bytes()
  cc(air,'in.c','in.o','-O2',flag);clean('in.o')
  # Ordinary calls remain ordinary, unlike the explicit __builtin_ spellings.
  cc(air,'plain.c','plain.o','-O2',flag);assert undef('plain.o')=={'memcpy'},undef('plain.o')
  cc(air,'agg.c','agg.o','-O2',flag);assert undef('agg.o')=={'memmove'},undef('agg.o')
  cc(host,'big.c','big.o','-O0')
  cc(air,'rt.c','rt.o','-O0',flag);clean('rt.o')
  link(air,['start.o','agg.o','big.o','rt.o'],'agg')
  print(f'{len(sizes)} lengths; hosted independent GCC oracle and 6 AIR no-libc configurations; explicit dynamic paths self-contained; aggregate linked with supplied memmove')
if __name__=='__main__':main()
