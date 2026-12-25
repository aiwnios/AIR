#!/usr/bin/env python3
"""Compile GNU x86-64 non-local-jump receivers/jumpers independently in GCC/AIR."""
import itertools
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

RECEIVER = r'''
#if !__has_builtin(__builtin_setjmp) || !__has_builtin(__builtin_longjmp)
#error GNU nonlocal-jump builtins are not advertised
#endif
#define U __UINTPTR_TYPE__
struct pad { U j[5]; U outside; };
extern void jump_erased(void (*)(void *), void *);
extern void touch(void *, unsigned);
extern void observe_unwind(void);
static __attribute__((noinline)) int window(void (*leave)(void *), long input) {
  struct pad older={{0,0,0,91,92},93};
  struct pad newer={{0,0,0,81,82},83};
  volatile int phase=0;
  volatile long report=input;
  unsigned char *keep=__builtin_alloca(48);
  touch(keep,48);
  volatile U younger=0;
  if (__builtin_setjmp(older.j) == 1) {
    observe_unwind();
    unsigned char *again=__builtin_alloca(72);
    if ((U)again!=younger || phase!=2 || report!=input+13 ||
        keep[0]!=48 || keep[47]!=95 || older.j[3]!=91 || older.j[4]!=92 || older.outside!=93 ||
        newer.j[3]!=81 || newer.j[4]!=82 || newer.outside!=83)
      return 233;
    return (int)report;
  }
  if (!__builtin_setjmp(newer.j)) {
    unsigned char *addr=__builtin_alloca(72);
    touch(addr,72);
    younger=(U)addr;
    phase=1;
    report+=8;
    jump_erased(leave,newer.j);
    return 234;
  }
  if (phase!=1 || report!=input+8) return 235;
  phase=2;
  report+=5;
  jump_erased(leave,older.j);
  return 236;
}
int receiver(void (*leave)(void *), long input) {
  return window(leave,input);
}
int revisit_site(void (*leave)(void *)) {
  typedef U Word5[5];
  Word5 buffers[2];
  volatile unsigned n=0;
  do {
    if (__builtin_setjmp(buffers[n])) return n==2 ? 19 : 237;
  } while (++n!=2);
  jump_erased(leave,buffers[0]);
  return 238;
}
int direct_initial(void *p) { return __builtin_setjmp(p); }
'''
JUMPER = r'''
#define U __UINTPTR_TYPE__
extern void touch(void *, unsigned);
volatile U sink;
static __attribute__((noinline)) long deeper(void *p, unsigned depth) {
  unsigned char scratch[80+depth];
  touch(scratch,80+depth);
  if (depth) return deeper(p,depth-1)+scratch[0];
  __builtin_longjmp(p,1+0);
}
void jumper(void *p) { sink=deeper(p,3); }
__attribute__((ms_abi)) void mixed_ms_jump(void *p) { __builtin_longjmp(p,1); }
'''
HOST = r'''
#include <assert.h>
#include <execinfo.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
extern int receiver(void (*)(void *), long);
extern int revisit_site(void (*)(void *));
extern int direct_initial(void *);
extern void jumper(void *);
extern void mixed_ms_jump(void *) __attribute__((ms_abi));
extern int preserved(void);
void touch(void *p, unsigned n){
  for(unsigned i=0;i<n;++i)((unsigned char *)p)[i]=i+n;
}
void observe_unwind(void) {
  void *frames[12];
  assert(backtrace(frames,12)>4);
}
void ms_adapter(void *p) { mixed_ms_jump(p); }
static void *worker(void *opaque){
  uintptr_t result=receiver(jumper,(uintptr_t)opaque);
  void *frames[12];
  assert(backtrace(frames,12)>2);
  pthread_exit((void *)result);
}
int main(void){
  uintptr_t buf[5]={0,0,0,31,32};
  assert(direct_initial(buf)==0 && buf[1] && buf[2] && buf[3]==31 && buf[4]==32);
  assert(receiver(jumper,25)==38);
  assert(receiver(ms_adapter,30)==43);
  assert(revisit_site(jumper)==19);
  assert(preserved()==1);
  pthread_t a,b;void *ar=0,*br=0;
  assert(!pthread_create(&a,0,worker,(void *)31));
  assert(!pthread_create(&b,0,worker,(void *)35));
  assert(!pthread_join(a,&ar) && !pthread_join(b,&br));
  assert((uintptr_t)ar==44 && (uintptr_t)br==48);
  puts("five-word GNU jumps: stack, non-LIFO, callee-saved, mixed ABI, pthread exit OK");
}
'''
ABI = r'''
.text
.globl jump_erased
.type jump_erased,@function
jump_erased:
  .cfi_startproc
  mov %rdi,%rax
  mov %rsi,%rdi
  push %rbp
  .cfi_def_cfa_offset 16
  .cfi_offset %rbp,-16
  mov %rsp,%rbp
  .cfi_def_cfa_register %rbp
  push %rbx
  push %r12
  push %r13
  push %r14
  push %r15
  .cfi_offset %rbx,-24
  .cfi_offset %r12,-32
  .cfi_offset %r13,-40
  .cfi_offset %r14,-48
  .cfi_offset %r15,-56
  sub $8,%rsp
  mov $40,%ebx
  mov $41,%r12d
  mov $42,%r13d
  mov $43,%r14d
  mov $44,%r15d
  call *%rax
  ud2
  .cfi_endproc
.size jump_erased,.-jump_erased
.globl preserved
.type preserved,@function
preserved:
  .cfi_startproc
  push %rbx
  push %r12
  push %r13
  push %r14
  push %r15
  .cfi_def_cfa_offset 48
  .cfi_offset %rbx,-16
  .cfi_offset %r12,-24
  .cfi_offset %r13,-32
  .cfi_offset %r14,-40
  .cfi_offset %r15,-48
  mov $90,%ebx
  mov $91,%r12d
  mov $92,%r13d
  mov $93,%r14d
  mov $94,%r15d
  lea jumper(%rip),%rdi
  mov $27,%esi
  call receiver
  cmp $40,%eax
  jne 1f
  cmp $90,%ebx
  jne 1f
  cmp $91,%r12d
  jne 1f
  cmp $92,%r13d
  jne 1f
  cmp $93,%r14d
  jne 1f
  cmp $94,%r15d
  jne 1f
  mov $1,%eax
  jmp 2f
1: xor %eax,%eax
2:
  pop %r15
  pop %r14
  pop %r13
  pop %r12
  pop %rbx
  .cfi_def_cfa_offset 8
  ret
  .cfi_endproc
.size preserved,.-preserved
.section .note.GNU-stack,"",@progbits
'''
NEGATIVE = (
    ("void f(long *p){ __builtin_longjmp(p,2); }", "integer constant 1"),
    ("void f(long *p,int n){ __builtin_longjmp(p,n); }", "integer constant 1"),
    ("void f(int p){ __builtin_longjmp(p,1); }", "generic object pointer"),
    ("int f(const long *p){ return __builtin_setjmp(p); }", "writable generic object pointer"),
    ("int f(long *p,int n){return n+__builtin_setjmp(p);}", "direct statement or controlling expression"),
    ("int f(long *p,int n){char a[n]; if (__builtin_setjmp(p)) return a[n-1]; return 0;}", "with a VLA"),
    ("__attribute__((ms_abi)) int f(long *p){return __builtin_setjmp(p);}", "returns-twice introspection"),
    ("int f(long *p){__asm__ volatile(\"nop\" : : : \"rbx\"); return __builtin_setjmp(p);}",
     "cannot preserve inline asm callee-saved register state"),
)


def run(*argv, **opts):
    return sp.run(argv, check=True, timeout=30, **opts)


def main():
    if platform.machine() not in ('x86_64','amd64') or sys.platform != 'linux':
        return 77
    air, gcc = (str(pathlib.Path(s).resolve()) for s in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='air-gnu-nonlocal-') as name:
        p = pathlib.Path(name)
        for file, text in (('receiver.c',RECEIVER),('jumper.c',JUMPER),('host.c',HOST),('abi.S',ABI)):
            (p/file).write_text(text)
        run(gcc, '-O2', '-g', '-c', p/'host.c', '-o', p/'host.o')
        run(gcc, '-c', p/'abi.S', '-o', p/'abi.o')
        # Compiler-owned nonlocal transfers must not re-enter user asm
        # through #APP. AIR emits their bytes and unwind boundary itself.
        run(air, '-O2', '-g', '-fasynchronous-unwind-tables', '-S',
            p/'jumper.c', '-o', p/'jumper-air.s')
        assembly = (p/'jumper-air.s').read_text()
        if '#APP' in assembly or assembly.count('.cfi_undefined 16') != 2:
            raise RuntimeError("GNU nonlocal transfer lost native AIR bytes or CFI")
        for variant in (('-fno-integrated-as',), ('--air-schedule=full','-fintegrated-as')):
            for opt in ('-O0','-O2'):
                for name,cc in itertools.product(('receiver','jumper'),(air,gcc)):
                    # Some GCC builds default to CET, which adds a saved shadow
                    # stack pointer and moves RSP in the GNU jump buffer.
                    # AIR implements the non-CET three-word layout tested here.
                    flags = variant if cc == air else ('-fcf-protection=none',)
                    run(cc,'-std=gnu11',opt,'-fPIC','-g','-fasynchronous-unwind-tables',
                        *flags, '-c',p/(name+'.c'),
                        '-o',p/(name+('A' if cc==air else 'G')+'.o'))
                for x,y in itertools.product('AG',repeat=2):
                    run(gcc,p/'host.o',p/'abi.o',p/('receiver'+x+'.o'),p/('jumper'+y+'.o'),
                        '-pthread','-o',p/'native')
                    schedule = 'full' if '--air-schedule=full' in variant else 'default'
                    print(f"receiver={x}, jumper={y}, {opt}, scheduler={schedule}", flush=True)
                    run(p/'native')
        for i,(source,diag) in enumerate(NEGATIVE):
            (p/'invalid.c').write_text(source)
            result=sp.run((air,'-std=gnu11','-O2','-c',p/'invalid.c','-o',p/'invalid.o'),
                          capture_output=True,text=True,timeout=30)
            assert result.returncode and diag in result.stderr, (i,result.stderr)
            assert not (p/'invalid.o').exists()
        # The VLA is independently valid; only combining it with a GNU
        # capture in the same function is outside the native contract.
        # Declaring the VLA after the capture also must not bypass the check.
        unit=p/'after.c'; out=p/'after.o'
        unit.write_text('int f(long *p,int n){ if (__builtin_setjmp(p)) return 1; char a[n]; a[0]=2; return a[0]; }')
        fe=pathlib.Path(air).with_name('airc23-fe')
        for opt in ('--air-skip-verify','--air-verify'):
            for mode in ('--emit-air-obj','--emit-air-asm'):
                r=sp.run([fe,'-O2',opt,mode,'-o',out,unit],capture_output=True,text=True)
                assert r.returncode and 'with a VLA' in r.stderr and not out.exists(),(opt,mode,r.stderr)
    return 0

if __name__ == '__main__':
    sys.exit(main())
