#!/usr/bin/env python3
"""Microsoft-ABI function definitions on native x86-64 ELF."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

UNIT = r'''
#define MS __attribute__((ms_abi,noinline))
extern long sysv_helper(long,long,long,long,long,long,long,long);
extern long clobber_ms_saved(void), bt_depth(void);
extern long __attribute__((ms_abi)) gcc_ms(long,long,long,long,long,long);
typedef long (__attribute__((ms_abi)) *MsFn)(long,long,long,long,long,long);
MS long preserve(long a,long b,long c,long d,long e,long f) {
  return a+2*b+3*c+4*d+5*e+6*f + clobber_ms_saved();
}
MS long rec(long n,long a,long b,long c,long d,long e) {
  if(n>0) return rec(n-1,a+1,b+2,c+3,d+4,e+5)+n;
  return a+2*b+3*c+4*d+5*e;
}
MS long eight(long a,long b,long c,long d,long e,long f,long g,long h) {
  return sysv_helper(a,b,c,d,e,f,g,h)+1;
}
extern __typeof__(eight) eight_alias __attribute__((alias("eight")));
MS double mix17(double a,long b,float c,long d,float e,long f,double g,long h,
                float i,long j,double k,long l,double m,long n,float o,long p,double q) {
  return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i+10*j+11*k+12*l+13*m+14*n+15*o+16*p+17*q+0.25;
}
MS float float_ret(float a,long b,double c,long d,float e) { return a+2*b+3*c+4*d+5*e; }
MS long narrow(signed char a,unsigned short b,int c,unsigned d,signed char e) {
  return (long)a + 2*(long)b + 3*(long)c + 4*(long)d + 5*(long)e;
}
MS long ms_bt(void) { return bt_depth()+11; }
MS long call_gcc_ms(long a,long b,long c,long d,long e,long f) { return gcc_ms(a,b,c,d,e,f)+17; }
long call_pointer(MsFn p,long a,long b,long c,long d,long e,long f){return p(a,b,c,d,e,f);}
MsFn entry_address(void) { return preserve; }
'''

HOST = r'''
#include <assert.h>
#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MS __attribute__((ms_abi))
typedef long (MS *MsFn)(long,long,long,long,long,long);
extern long MS preserve(long,long,long,long,long,long), rec(long,long,long,long,long,long);
extern long MS eight(long,long,long,long,long,long,long,long), eight_alias(long,long,long,long,long,long,long,long);
extern double MS mix17(double,long,float,long,float,long,double,long,float,long,double,long,double,long,float,long,double);
extern float MS float_ret(float,long,double,long,float);
extern long MS narrow(signed char,unsigned short,int,unsigned,signed char), ms_bt(void), call_gcc_ms(long,long,long,long,long,long);
extern long call_pointer(MsFn,long,long,long,long,long,long), abi_probe(MsFn);
extern MsFn entry_address(void);
__attribute__((noinline)) long clobber_ms_saved(void) {
  asm volatile("mov $0x1234,%%rdi; mov $0x5678,%%rsi;"
               "pxor %%xmm6,%%xmm6;pxor %%xmm7,%%xmm7;pxor %%xmm8,%%xmm8;pxor %%xmm9,%%xmm9;"
               "pxor %%xmm10,%%xmm10;pxor %%xmm11,%%xmm11;pxor %%xmm12,%%xmm12;"
               "pxor %%xmm13,%%xmm13;pxor %%xmm14,%%xmm14;pxor %%xmm15,%%xmm15" :::
               "rdi","rsi","xmm6","xmm7","xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15");
  return 400;
}
long sysv_helper(long a,long b,long c,long d,long e,long f,long g,long h) {
  return clobber_ms_saved() + a-b+c-d+e-f+g-h;
}
MS long gcc_ms(long a,long b,long c,long d,long e,long f) { return a-b+c-d+e-f+50; }
__attribute__((noinline)) long bt_depth(void) {
  void *buf[32];int n=backtrace(buf,32);char **syms=backtrace_symbols(buf,n);
  int found=0;
  for(int j=0;j<n;++j)if(strstr(syms[j],"(main+"))found=1;
  free(syms);
  return found?77:0;
}
int main(void) {
  assert(abi_probe(preserve)==491);
  assert(entry_address()==preserve);
  assert(call_pointer(entry_address(),1,2,3,4,5,6)==491);
  assert(call_pointer(gcc_ms,1,2,3,4,5,6)==47);
  assert(call_gcc_ms(1,2,3,4,5,6)==64);
  assert(rec(3,10,20,30,40,50)==721);
  assert(eight(1,2,3,4,5,6,7,8)==397);
  /* Symbol identity test: GCC can constant-fold different declarations as
     unequal even for aliases. Materialize both addresses separately. */
  __typeof__(&eight) volatile ep=eight, ap=eight_alias;
  assert(ep==ap && ap(1,2,3,4,5,6,7,8)==397);
  assert(mix17(1.,2,3.f,4,5.f,6,7.,8,9.f,10,11.,12,13.,14,15.f,16,17.)==1785.25);
  assert(float_ret(1.25f,2,3.5,4,5.75f)==60.5f);
  assert(narrow(-7,65514,-33,0xfedcbabc,-105)==4L*0xfedcbabcL+130397L);
  assert(ms_bt()==88);
  puts("MS ABI entry: positional FP/GPR, stack, recursion, alias, address, nonvolatile and unwind OK");
}
'''

# GCC's SysV helper intentionally clobbers the full Win64-only preserved
# register set. Check the Microsoft callee restores it to independent values.
PROBE = r'''
.text
.globl abi_probe
.type abi_probe,@function
abi_probe:
  pushq %rbp
  movq %rsp,%rbp
  subq $48,%rsp
  movq %rdi,%r11
  movabsq $0xdeadca11cafef00d,%rdi
  movabsq $0xf00dc0015afeab1e,%rsi
'''+''.join(f'  movups .Lpat+{16*i}(%rip),%xmm{i+6}\n' for i in range(10))+r'''
  movl $1,%ecx
  movl $2,%edx
  movl $3,%r8d
  movl $4,%r9d
  movq $5,32(%rsp)
  movq $6,40(%rsp)
  call *%r11
  movabsq $0xdeadca11cafef00d,%r10
  cmpq %r10,%rdi
  jne .Lbad
  movabsq $0xf00dc0015afeab1e,%r10
  cmpq %r10,%rsi
  jne .Lbad
'''+''.join(f'  pcmpeqb .Lpat+{16*i}(%rip),%xmm{i+6}\n  pmovmskb %xmm{i+6},%r10d\n  cmpl $65535,%r10d\n  jne .Lbad\n' for i in range(10))+r'''
  leave
  ret
.Lbad:
  movq $-99,%rax
  leave
  ret
.size abi_probe,.-abi_probe
.section .rodata
.p2align 4
.Lpat:
'''+''.join(f'  .quad {0x4841454001020304+i}, {0x5078592a0708cfa1+i*3}\n' for i in range(10))+r'''
.section .note.GNU-stack,"",@progbits
'''

# The private SysV body has no FP instructions and every call is explicitly
# Microsoft ABI. Check machine code plus the actual register contract.
GPR_UNIT = r'''
#define MS __attribute__((ms_abi,noinline))
extern long __attribute__((ms_abi)) gcc_ms(long,long,long,long,long,long);
extern long __attribute__((ms_abi)) gcc_ms_bt(void);
typedef long (__attribute__((ms_abi)) *MsFn)(long,long,long,long,long,long);
extern MsFn const gpr_callback;
MS long gpr_leaf(long a,long b,long c,long d,long e,long f) {
  return a+2*b+3*c+4*d+5*e+6*f;
}
MS long gpr_calls(long a,long b,long c,long d,long e,long f) {
  return gcc_ms(a,b,c,d,e,f)+gpr_callback(a,b,c,d,e,f)+17;
}
MS long gpr_eight(long a,long b,long c,long d,long e,long f,long g,long h) {
  return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h;
}
MS long gpr_recur(long n,long a,long b,long c,long d,long e) {
  return n>0 ? gpr_recur(n-1,a+1,b+2,c+3,d+4,e+5)+n : a+2*b+3*c+4*d+5*e;
}
MS void gpr_store(long *p,long a,long b,long c,long d,long e) { *p=a+b+c+d+e; }
MS long gpr_bt(void) { return gcc_ms_bt()+5; }
'''

GPR_HOST = r'''
#include <assert.h>
#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MS __attribute__((ms_abi,noinline))
typedef long (__attribute__((ms_abi)) *MsFn)(long,long,long,long,long,long);
extern long MS gpr_leaf(long,long,long,long,long,long), gpr_calls(long,long,long,long,long,long);
extern long MS gpr_eight(long,long,long,long,long,long,long,long), gpr_recur(long,long,long,long,long,long);
extern long MS gpr_bt(void);
extern void MS gpr_store(long *,long,long,long,long,long);
extern long abi_probe(MsFn);
MS long gcc_ms(long a,long b,long c,long d,long e,long f) {
  asm volatile("pxor %%xmm0,%%xmm0; pxor %%xmm5,%%xmm5" ::: "xmm0","xmm5");
  return a-b+c-d+e-f+50;
}
MsFn const gpr_callback=gcc_ms;
MS long gcc_ms_bt(void) {
  void *buf[32];int n=backtrace(buf,32);char **syms=backtrace_symbols(buf,n);
  int found=0;
  for(int j=0;j<n;++j)if(strstr(syms[j],"(main+"))found=1;
  free(syms);
  return found?77:0;
}
int main(void) {
  assert(abi_probe(gpr_leaf)==91);
  assert(abi_probe(gpr_calls)==111);
  assert(gpr_eight(1,2,3,4,5,6,7,8)==204);
  assert(gpr_recur(3,10,20,30,40,50)==721);
  long stored=0;gpr_store(&stored,1,2,3,4,5);assert(stored==15);
  assert(gpr_bt()==82);
  puts("MS ABI GPR-only entry: stack, direct/indirect calls, nonvolatile registers and unwind OK");
}
'''

GPR_NEG = [
 ("__attribute__((ms_abi)) float f(float a){return a;}", "fixed integer/pointer/void interface"),
 ("__attribute__((ms_abi)) int f(float a){return (int)a;}", "integer/pointer parameters"),
 ("int sysv(int); __attribute__((ms_abi)) int f(int a){return sysv(a);}", "SysV call to 'sysv'"),
 ("__attribute__((ms_abi)) int f(int (*p)(int),int a){return p(a);}", "indirect SysV call"),
 ("__attribute__((ms_abi)) void f(void){__asm__ volatile(\"nop\");}", "assembly or nonlocal control"),
 ("extern _Thread_local int tls; __attribute__((ms_abi)) int f(void){return tls;}", "lowered SysV helper"),
 ("struct S{char x[256];}; __attribute__((ms_abi)) void f(struct S *d,const struct S *s){*d=*s;}",
  "lowered SysV helper"),
]


NEG = [
 ("__attribute__((ms_abi)) int f(int a, ...){return a;}", "fixed prototype"),
 ("struct S{int x;}; __attribute__((ms_abi)) struct S f(void){return (struct S){1};}", "scalar or void result"),
 ("struct S{int x;}; __attribute__((ms_abi)) int f(struct S x){return x.x;}", "scalar parameters"),
 ("__attribute__((ms_abi)) long double f(long double x){return x;}", "scalar or void result"),
 ("__attribute__((ms_abi)) void *f(void){return __builtin_return_address(0);}", "return-address"),
 ("__attribute__((ms_abi)) void *f(void){return __builtin_frame_address(1);}", "caller-frame"),
 ("extern int _setjmp(void *); __attribute__((ms_abi)) int f(void *p){return _setjmp(p);}", "returns-twice"),
 ("__attribute__((ms_abi)) int f(void){return 1;} extern int a(void) __attribute__((alias(\"f\")));", "same calling convention"),
 ("extern int __attribute__((ms_abi)) f(int); int (*p)(int)=f;", "calling convention"),
]


def test_lowered_helpers(air,gcc,d,probe):
    # Keep TLSGD dynamic: the test function is in a DSO, the TLS variable in
    # the executable. AIR also emits a SysV memmove for the aggregate copy.
    # Its implementation may overwrite XMM6; the MS entry must preserve it.
    unit=d/'tls_unit.c'; host=d/'tls_host.c'; wrapper=d/'tls_wrap.s'
    obj=d/'tls_unit.o'; lib=d/'libtls_entry.so'; exe=d/'tls_host'
    unit.write_text(
        "struct S{char x[256];}; extern struct S src,dst; extern _Thread_local long tls;"
        "__attribute__((ms_abi)) "
        "long tls_entry(long a,long b,long c,long d,long e,long z)"
        "{dst=src;return tls+dst.x[10]+a+2*b+3*c+4*d+5*e+6*z;}\n")
    wrapper.write_text(
        ".text\n.globl __wrap_memmove\n.hidden __wrap_memmove\n"
        "__wrap_memmove:\npxor %xmm6,%xmm6\njmp __real_memmove@PLT\n"
        '.section .note.GNU-stack,"",@progbits\n')
    host.write_text(
        "struct S{char x[256];}; struct S src,dst; _Thread_local long tls=400; typedef long (__attribute__((ms_abi)) "
        "*F)(long,long,long,long,long,long); extern __typeof__(*(F)0) tls_entry;"
        "extern long abi_probe(F); int main(void){if(abi_probe(tls_entry)!=491)return 1;"
        "tls=-100;src.x[10]=42;return abi_probe(tls_entry)!=33 || dst.x[10]!=42;}\n")
    sp.run([air,'-O2','-fPIC','-c',unit,'-o',obj],check=True)
    sp.run([gcc,'-fPIC','-shared','-Wl,--wrap=memmove',obj,wrapper,'-o',lib],check=True)
    sp.run([gcc,'-rdynamic',host,probe,'-L'+str(d),'-ltls_entry','-Wl,-rpath,$ORIGIN','-o',exe],check=True)
    sp.run([exe],check=True,timeout=10)
    # The GPR-only entry cannot spill XMM registers. Refuse the helper rather
    # than emitting this DSO with a broken preservation contract.
    obj.unlink()
    for opt in ('-O0','-O2'):
        bad=sp.run([air,opt,'-fPIC','-mgeneral-regs-only','-c',unit,'-o',obj],
                   capture_output=True,text=True)
        assert bad.returncode and 'lowered SysV helper' in bad.stderr and not obj.exists(),bad.stderr


def main():
    if platform.machine() != 'x86_64' or sys.platform != 'linux': return 77
    air=Path(sys.argv[1]).resolve(); gcc=sys.argv[2]
    with tempfile.TemporaryDirectory() as work:
        d=Path(work); unit=d/'unit.c';host=d/'host.c';probe=d/'probe.s';obj=d/'unit.o';exe=d/'test'
        unit.write_text(UNIT);host.write_text(HOST);probe.write_text(PROBE)
        guards=['-g','-fno-omit-frame-pointer','-fasynchronous-unwind-tables']
        outputs=[]
        for cc, flags in [(gcc,['-O2']), (air,['-O0']), (air,['-O2']), (air,['-O2','--air-schedule=full'])]:
            sp.run([cc,'-std=gnu11',*flags,*guards,'-c',unit,'-o',obj],check=True)
            if cc==air:
                x=sp.check_output(['readelf','--debug-dump=frames',obj],text=True)
                for reg in ('rdi','rsi','xmm6','xmm15'):
                    assert re.search(fr'DW_CFA_offset:.*\({reg}\)',x),reg
            sp.run([gcc,'-O2','-fno-optimize-sibling-calls','-rdynamic',*guards,host,probe,obj,'-o',exe],check=True)
            outputs.append(sp.check_output([exe],timeout=10))
        assert len(set(outputs))==1,outputs
        test_lowered_helpers(air,gcc,d,probe)
        for source,label in NEG:
            unit.write_text(source)
            invalid=d/'invalid.o'
            bad=sp.run([air,'-std=gnu11','-O2','-c',unit,'-o',invalid],capture_output=True,text=True)
            assert bad.returncode!=0 and label in bad.stderr and not invalid.exists(),(source,label,bad.stderr)
        # Skipping redundant IR shape verification must not turn a native
        # entry-contract error into an object (or even textual assembly).
        unit.write_text('__attribute__((ms_abi)) void *f(void){return __builtin_return_address(0);}')
        for opt in ('--air-skip-verify','--air-verify'):
            for mode in ('--emit-air-obj','--emit-air-asm'):
                bad=sp.run([air.with_name('airc23-fe'),'-O2',opt,mode,'-o',invalid,unit],
                           capture_output=True,text=True)
                assert bad.returncode and 'return-address' in bad.stderr and not invalid.exists(),(opt,mode,bad.stderr)
        print(outputs[0].decode().strip(),f'({len(NEG)} rejected cases)')
        unit.write_text(GPR_UNIT);host.write_text(GPR_HOST)
        gpr_outputs=[]
        for cc, flags in [(gcc,['-O2','-mgeneral-regs-only']),
                          (air,['-O0','-mgeneral-regs-only']),
                          (air,['-Os','-mgeneral-regs-only']),
                          (air,['-O2','-mno-sse','--air-schedule=full'])]:
            sp.run([cc,'-std=gnu11',*flags,*guards,'-c',unit,'-o',obj],check=True)
            if cc==air:
                code=sp.check_output(['objdump','-dr',obj],text=True)
                assert not re.search(r'%(?:[xyz]mm[0-9]+|st\([0-9]+\))',code),code
                frames=sp.check_output(['readelf','--debug-dump=frames',obj],text=True)
                for reg in ('rdi','rsi'):
                    assert re.search(fr'DW_CFA_offset:.*\({reg}\)',frames),reg
                assert not re.search(r'DW_CFA_offset:.*\(xmm[0-9]+\)',frames),frames
            sp.run([gcc,'-O2','-rdynamic',*guards,host,probe,obj,'-o',exe],check=True)
            gpr_outputs.append(sp.check_output([exe],timeout=10))
        assert len(set(gpr_outputs))==1,gpr_outputs
        for source,label in GPR_NEG:
            unit.write_text(source)
            bad=sp.run([air,'-std=gnu11','-O2','-mgeneral-regs-only','-c',unit,'-o',invalid],
                       capture_output=True,text=True)
            assert bad.returncode!=0 and label in bad.stderr and not invalid.exists(),(source,label,bad.stderr)
        print(gpr_outputs[0].decode().strip(),f'({len(GPR_NEG)} rejected cases)')
    return 0


if __name__=='__main__':
    sys.exit(main())
