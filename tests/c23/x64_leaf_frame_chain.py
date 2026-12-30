"""An empty physical frame is still a frame: do not omit rbp or real stack slots."""
import os,pathlib,re,subprocess as sp,sys,tempfile
cc,host=map(os.path.abspath,sys.argv[1:3])
unit=r'''
typedef unsigned long U; typedef struct {unsigned short v;} Counter;
extern U probe(U,U *);
__attribute__((noinline)) U own(void){return (U)__builtin_frame_address(0);}
__attribute__((noinline)) U plain(U a,U b){U v=a+b;return v^b;}
__attribute__((noinline)) Counter advance(Counter a){return (Counter){(unsigned short)(a.v-8)};}
__attribute__((noinline)) U with_call(U x){U x0=x+7; return probe(x,&x0)+x0;}
__attribute__((noinline)) U stack_arg(U a,U b,U c,U d,U e,U f,U g){U j=g+1;return j+a+b+c+d+e+f;}
__attribute__((noinline)) U real_stack(U x){volatile U v[8]; v[x&7]=x+1;return v[x&7];}
__attribute__((noinline)) U dyn(U x){volatile unsigned char *p=__builtin_alloca(48+(x&15));p[x&15]=(unsigned char)x;return p[x&15];}
__attribute__((noinline)) U vararg(U n,...){__builtin_va_list ap;__builtin_va_start(ap,n);U x=__builtin_va_arg(ap,U);__builtin_va_end(ap);return n+x;}
'''
driver=r'''
#include <stdio.h>
typedef unsigned long U;typedef struct {unsigned short v;} Counter;
extern U plain(U,U),with_call(U),real_stack(U),dyn(U),vararg(U,...),stack_arg(U,U,U,U,U,U,U);extern Counter advance(Counter);
__attribute__((noinline)) U probe(U x,U *p){
 void **mine=(void**)__builtin_frame_address(0);void **caller=(void**)__builtin_frame_address(1);
 if(!caller || mine[0]!=caller || !caller[0])__builtin_trap();*p^=x*17;return *p+31;
}
extern int exact_frame(void);
int main(void){if(!exact_frame())return 2;U h=7;for(unsigned i=0;i<512;i++){Counter c={(unsigned short)h};h^=plain(h,i)+advance(c).v;h+=with_call(h)+real_stack(h)+dyn(h)+vararg(h,(U)i)+stack_arg(h,i,i,h,i,h,i);}printf("%016lx\n",h);}
'''
with tempfile.TemporaryDirectory() as td:
 d=pathlib.Path(td)
 def run(*cmd):return sp.check_output(cmd,cwd=d,stderr=sp.PIPE,text=True)
 (d/'f.c').write_text(unit);(d/'main.c').write_text(driver)
 # The wrapper captures the expected callee frame before CALL and PUSH RBP.
 # It neither dereferences the returned dead frame nor assumes GCC's local layout.
 (d/'wrapper.S').write_text('''	.text
.globl exact_frame
.type exact_frame,@function
exact_frame:
	push %rbx
	lea -16(%rsp),%rbx
	call own
	cmp %rbx,%rax
	sete %al
	movzbl %al,%eax
	pop %rbx
	ret
.section .note.GNU-stack,"",@progbits
''')
 run(host,'-c','wrapper.S','-o','wrapper.o')
 run(host,'-O2','-fno-omit-frame-pointer','-c','main.c','-o','main.o')
 run(host,'-O2','-fno-omit-frame-pointer','f.c','main.o','wrapper.o','-o','ref');want=run('./ref')
 for flags,on in [(('-O3','-g','-fno-omit-frame-pointer'),True),
                  (('-O3','-fno-omit-frame-pointer'),True),
                  (('-O3','-g','-fno-omit-frame-pointer','--no-air-x64-frame-chain'),False),
                  (('-O3','-g','-fno-omit-frame-pointer','--air-x64-frame-chain','--no-air-c-direct-scalar-homes'),False),
                  (('-O3','-g','-fno-omit-frame-pointer','-fasynchronous-unwind-tables'),False),
                  (('-O3','-g','-fomit-frame-pointer'),False)]:
  run(cc,*flags,'-fverbose-asm','-S','f.c','-o','f.s')
  asm=(d/'f.s').read_text()
  own_on = (on or '--air-x64-frame-chain' in flags) and '-fno-omit-frame-pointer' in flags
  assert ('AIR physical frame observer own:' in asm)==own_on,flags
  for name in ('plain','advance'):assert (f'AIR frame chain {name}:' in asm)==on,(name,flags)
  for name in ('with_call','real_stack','dyn','vararg','stack_arg'):assert f'AIR frame chain {name}:' not in asm,(name,flags)
  run(host,'f.s','main.o','wrapper.o','-o','run')
  if '-fno-omit-frame-pointer' in flags:
   assert run('./run')==want,flags
   own=run('objdump','-d','--disassemble=own','run')
   assert re.search(r'push\s+%rbp',own) and re.search(r'mov\s+%rsp,%rbp',own),own
   if own_on:
    assert not re.search(r'sub\s+\$0x[0-9a-f]+,%rsp',own),own
    assert re.search(r'mov\s+%rbp,%rax',own),own
   for name in ('plain','advance'):
    code=run('objdump','-d','--disassemble='+name,'run')
    assert re.search(r'push\s+%rbp',code) and re.search(r'mov\s+%rsp,%rbp',code),(flags,name)
    assert re.search(r'pop\s+%rbp',code),(flags,name)
    if on:assert not re.search(r'sub\s+\$0x[0-9a-f]+,%rsp',code),code
  if '-fasynchronous-unwind-tables' in flags:assert 'DW_CFA_def_cfa' in run('readelf','-wf','run')
 # Run observer independently when caller frame pointers are not requested.
 (d/'own.c').write_text('typedef unsigned long U; __attribute__((noinline)) U own(void){return (U)__builtin_frame_address(0);}')
 (d/'obs.c').write_text('extern int exact_frame(void);int main(void){return !exact_frame();}')
 for flags in [('-O0','-fomit-frame-pointer'),('-O2','-fomit-frame-pointer'),
               ('-O3','-g','-fomit-frame-pointer'),('-O3','-g','-fno-omit-frame-pointer'),
               ('-O3','-g','-fno-omit-frame-pointer','-fasynchronous-unwind-tables')]:
  for asm_flags in [(),('-fno-integrated-as',)]:
   run(cc,*flags,*asm_flags,'-c','own.c','-o','own.o')
   run(host,'obs.c','wrapper.o','own.o','-o','observe')
   assert run('./observe')=='',flags
print('frame chain, real stack, caller chain, stack args and CFI checks:',want.strip())
