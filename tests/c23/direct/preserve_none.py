"""Cross-check the shared six-register AMD64 preserve_none ABI with system compilers."""
from pathlib import Path
import tempfile,subprocess as sp,sys,os,shutil,re,resource
cc=str(Path(sys.argv[1]).resolve())
header="""
#define PN __attribute__((preserve_none))
typedef unsigned long U;
typedef U (PN *Fn)(U,U,U,U,U,U);
extern U PN foreign(U,U,U,U,U,U),sink(U,U,U,U,U,U);
extern U PN relay(U,U,U,U,U,U);
extern U plain(U,U,U,U,U,U),indirect(Fn,U,U,U,U,U,U);
typedef struct State { U salt,visits; } State;
typedef struct Table Table;
typedef U (PN *Handler)(State *,U,U,U,Table *,int);
struct Table { Handler jump[2]; };
extern U PN dispatch(State *,U,U,U,Table *,int);
extern U helper(U *,U,int);
extern U invoke(void);
"""
air="""
#if !__has_attribute(preserve_none) || !__has_attribute(musttail)
#error native preserve_none/musttail missing
#endif
U PN sink(U a,U b,U c,U d,U e,U f){
 return 3*a+5*b+7*c+11*d+13*e+17*f;
}
U PN relay(U a,U b,U c,U d,U e,U f){
  __attribute__((musttail)) return foreign(b,c,d,e,f,a);
}
U plain(U a,U b,U c,U d,U e,U f){return foreign(a,b,c,d,e,f)+23;}
U indirect(Fn fn,U a,U b,U c,U d,U e,U f){return fn(a,b,c,d,e,f)+31;}
/* Mixed pointer/int parameters, a real returning SysV helper and a
 * stack temporary before the next indirect transfer. Exercise repeated
 * physical argument assignments rather than a single idealized jump. */
U PN dispatch(State *state,U n,U a,U b,Table *tab,int tag){
 if(!n)return a+3*b+state->visits+(U)tag;
 U old=state->salt,temp;
 U k=helper(&temp,b,tag);
 if(n&4){a+=k;b^=temp;}else{a^=temp;b+=k;}
 ++state->visits;state->salt=old*5+17;
 __attribute__((musttail)) return tab->jump[tag&1](state,n-1,b,a+old,tab,(int)((tag+3)&7));
}
"""
foreign="""
U PN __attribute__((noinline)) foreign(U a,U b,U c,U d,U e,U f){
 U z=3*a+5*b+7*c+11*d+13*e+17*f;
 __asm__ volatile ("xor %%ebx,%%ebx;xor %%r12d,%%r12d;xor %%r13d,%%r13d;xor %%r14d,%%r14d;xor %%r15d,%%r15d" : "+a"(z) : : "rbx","r12","r13","r14","r15","cc");
 return z;
}
U helper(U *p,U x,int tag){*p=x*7+(unsigned)tag;return x^(U)(unsigned)(15-tag);}
static U reference(unsigned long n,U a,U b,U salt,int tag){
 U visits=0;
 while(n){
  U tmp=b*7+(unsigned)tag,k=b^(U)(unsigned)(15-tag);
  if(n&4){a+=k;b^=tmp;}else{a^=tmp;b+=k;}
  ++visits;U next=a+salt;a=b;b=next;salt=salt*5+17;tag=(tag+3)&7;--n;
 }
 return a+3*b+visits+(unsigned)tag;
}
int main(void){
 U a=2,b=3,c=5,d=7,e=11,f=13;
 U orig=3*a+5*b+7*c+11*d+13*e+17*f;
 if(sink(a,b,c,d,e,f)!=orig)return 1;
 if(relay(a,b,c,d,e,f)!=3*b+5*c+7*d+11*e+13*f+17*a)return 2;
 if(plain(a,b,c,d,e,f)!=orig+23)return 3;
 if(indirect(foreign,a,b,c,d,e,f)!=orig+31)return 4;
 if(indirect(sink,a,b,c,d,e,f)!=orig+31)return 5;
 State state={31,0};Table tab={{dispatch,dispatch}};
 if(dispatch(&state,300003,3,7,&tab,2)!=reference(300003,3,7,31,2)||state.visits!=300003)return 6;
 return invoke()!=1;
}
"""
# SysV callers may hold live values in these registers across an ordinary AIR
# function that happens to call a foreign preserve_none implementation.
asm=""".text
.globl invoke
.type invoke,@function
invoke:
push %rbx
push %r12
push %r13
push %r14
push %r15
mov $19,%ebx
mov $20,%r12d
mov $21,%r13d
mov $22,%r14d
mov $23,%r15d
mov $1,%edi
mov $2,%esi
mov $3,%edx
mov $4,%ecx
mov $5,%r8d
mov $6,%r9d
call plain
xor %eax,%eax
cmp $19,%ebx
jne 1f
cmp $20,%r12d
jne 1f
cmp $21,%r13d
jne 1f
cmp $22,%r14d
jne 1f
cmp $23,%r15d
jne 1f
inc %eax
1: pop %r15
pop %r14
pop %r13
pop %r12
pop %rbx
ret
.size invoke,.-invoke
.section .note.GNU-stack,"",@progbits
"""
def run(*a, reject=False):
 p=sp.run(a,text=True,capture_output=True,timeout=25,preexec_fn=(lambda:resource.setrlimit(resource.RLIMIT_STACK,(256*1024,256*1024))) if a[0]=="./check" else None)
 if reject:
  assert p.returncode and ('preserve_none' in p.stderr or 'musttail' in p.stderr),(a,p.stderr)
 elif p.returncode:
  raise AssertionError((a,p.returncode,p.stdout,p.stderr))
 return p.stdout
with tempfile.TemporaryDirectory() as td:
 os.chdir(td);Path('air.c').write_text(header+air);Path('foreign.c').write_text(header+foreign);Path('regs.S').write_text(asm)
 tested=0
 for ref in ('gcc','clang'):
  if not shutil.which(ref):continue
  probe=sp.run([ref,'-E','-P','-xc','-'],input='__has_attribute(preserve_none)\n',text=True,capture_output=True)
  if probe.stdout.strip()!='1':continue
  run(ref,'-O2','-c','foreign.c','-o','foreign.o');run(ref,'-c','regs.S','-o','regs.o')
  for flags in (['-O0'],['-O2'],['-O3-aggressive'],['-O3','-g','--air-c-direct-scalar-homes','--air-c-large-dispatch'],
                ['-O2','-g','-fno-omit-frame-pointer'],
                ['-O3','-g','-fno-omit-frame-pointer'],
                ['-O3','-g','-fno-omit-frame-pointer','--no-air-tail-framed-locals']):
   run(cc,*flags,'-c','air.c','-o','air.o');run(ref,'air.o','foreign.o','regs.o','-o','check');run('./check')
   dis=run('objdump','-dr','--disassemble=relay','air.o');assert re.search(r'\bjmpq?\s',dis) and not re.search(r'\bcallq?\s',dis),dis
  tested+=1
 if not tested:sys.exit(77)
 for n in ('U PN f(U,U,U,U,U,U,U);', 'double PN f(double);','U PN f(U,...);','U PN b(U); U a(U x){__attribute__((musttail)) return b(x);}'):
  Path('no.c').write_text('#define PN __attribute__((preserve_none))\ntypedef unsigned long U;\n'+n)
  run(cc,'-O2','-c','no.c','-o','no.o',reject=True)
print("matched preserve_none objects with",tested,"foreign compiler(s), including live SysV register sentinels")
