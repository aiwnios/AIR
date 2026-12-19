#!/usr/bin/env python3
"""GCC ABI and diagnostic checks for native x86 named address spaces."""
import os
import platform
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

SOURCE = r'''
#if !defined(__SEG_FS) || !defined(__SEG_GS)
#error compiler must advertise working named address spaces
#endif
typedef unsigned long __seg_gs gs_word;
typedef unsigned long __seg_fs fs_word;
_Static_assert(!__builtin_types_compatible_p(gs_word *,fs_word *), "distinct spaces");
_Static_assert(!__builtin_types_compatible_p(gs_word *,unsigned long *), "distinct from flat");
static volatile gs_word *choose(unsigned long raw, int i) {
  return i ? (volatile gs_word *)raw+i : (volatile gs_word *)raw;
}
unsigned long bump_gs(unsigned long offset,int i,unsigned long d) {
  volatile gs_word *p=choose(offset,i);
  unsigned long old=*p;
  *p=old+d;
  return *p;
}
unsigned long test_diff(unsigned long offset,int i) {
  gs_word *p=(gs_word *)offset;
  return (p+i)-p;
}
int narrow_gs(unsigned long offset,int i) {
  typedef volatile signed short __seg_gs short_gs;
  short_gs *p=(short_gs *)offset;
  return p[i]--;
}
unsigned char byte_gs(unsigned long offset,unsigned char b) {
  volatile unsigned char __seg_gs *p=(volatile unsigned char __seg_gs *)offset;
  unsigned char old=*p;*p=b;return old;
}
unsigned int integer_gs(unsigned long offset,unsigned int v) {
  volatile unsigned int __seg_gs *p=(volatile unsigned int __seg_gs *)offset;
  unsigned int old=*p;*p=v;return old;
}
float float_gs(unsigned long offset,float v) {
  volatile float __seg_gs *p=(volatile float __seg_gs *)offset;
  float old=*p;*p=v;return old;
}
double double_gs(unsigned long offset,double v) {
  volatile double __seg_gs *p=(volatile double __seg_gs *)offset;
  double old=*p;*p=v;return old;
}
void *same_as_aiwnios_gs(void *v) {
  *(void *__seg_gs *)0xf0=v;
  return *(void *__seg_gs *)0xf0;
}
void *read_fs_only(void) { return *(void *volatile __seg_fs *)0; }
/* Emitted, independently disassembled; deliberately never executed. */
void fs_store_asm_only(void *v) { *(void *volatile __seg_fs *)0xf8=v; }
unsigned long raw_offset(unsigned long offset) {
  gs_word *p=(gs_word *)offset;
  return (unsigned long)(unsigned long *)p;
}
'''
HOST = r'''
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
extern unsigned long bump_gs(unsigned long,int,unsigned long),test_diff(unsigned long,int),raw_offset(unsigned long);
extern int narrow_gs(unsigned long,int);
extern unsigned char byte_gs(unsigned long,unsigned char);
extern unsigned int integer_gs(unsigned long,unsigned int);
extern float float_gs(unsigned long,float);
extern double double_gs(unsigned long,double);
extern void *same_as_aiwnios_gs(void *),*read_fs_only(void);
struct region {
    unsigned long words[8]; short narrow[8]; unsigned char byte;
    unsigned int integer; float f; double d;
    _Alignas(8) unsigned char until_aiwnios_offset[136];
    void *aiwnios;
};
_Static_assert(offsetof(struct region,aiwnios)==0xf0,"test fixture offset");
static int checks(void) {
    unsigned long old_gs;
    struct region r={.words={13,17,19,23,29,31,37,41},.narrow={-7,1,-3,4,-5,2,-1,0},
                     .byte=0xde,.integer=0xfedcba97,.f=1.5f,.d=-3.75};
    if(syscall(SYS_arch_prctl,ARCH_GET_GS,&old_gs)<0 || syscall(SYS_arch_prctl,ARCH_SET_GS,&r)<0) {
      perror("child-local ARCH_SET_GS fixture");return 77;
    }
    void *fs_self;
    /* Read the host's actual initialized FS only, never change its base. */
    __asm__ volatile("movq %%fs:0,%0":"=r"(fs_self));
    unsigned bad=read_fs_only()!=fs_self;
    unsigned long checksum=0;
    for(int i=0;i<127;i++){
      int j=i&7;unsigned long before=r.words[j];
      unsigned long got=bump_gs(offsetof(struct region,words),j,i+1);
      bad|=got!=before+(unsigned long)i+1 || r.words[j]!=got;
      short n=r.narrow[j];bad|=narrow_gs(offsetof(struct region,narrow),j)!=n || r.narrow[j]!=n-1;
      bad|=test_diff(0,j)!=(unsigned)j;
      checksum=checksum*17+got+(unsigned long)n;
    }
    unsigned char old_byte=r.byte;
    bad|=byte_gs(offsetof(struct region,byte),0x6a)!=old_byte || r.byte!=0x6a;
    unsigned old_integer=r.integer;
    bad|=integer_gs(offsetof(struct region,integer),0xdecade17)!=old_integer || r.integer!=0xdecade17;
    bad|=float_gs(offsetof(struct region,f),-17.5f)!=1.5f || r.f!=-17.5f;
    bad|=double_gs(offsetof(struct region,d),12.5)!=-3.75 || r.d!=12.5;
    bad|=same_as_aiwnios_gs(&r.integer)!=&r.integer || r.aiwnios!=&r.integer;
    bad|=raw_offset(0x1234)!=0x1234;
    if(syscall(SYS_arch_prctl,ARCH_SET_GS,old_gs)<0)return 9;
    if(bad)return 5;
    printf("segments %lu\n",checksum);fflush(stdout);
    return 0;
}
int main(void){
    pid_t pid=fork();int status;
    if(pid<0)return 3;
    if(pid==0)_exit(checks());
    if(waitpid(pid,&status,0)<0||!WIFEXITED(status))return 4;
    return WEXITSTATUS(status);
}
'''
BAD = {
    'flat': ('int *f(int __seg_gs *p){return p;}', 'disjoint address spaces'),
    'void': ('void *f(void __seg_gs *p){return p;}', 'disjoint address spaces'),
    'other': ('int __seg_fs *f(int __seg_gs *p){return p;}', 'disjoint address spaces'),
    'nested': ('int **f(int __seg_gs **p){return p;}', 'disjoint address spaces'),
    'compare': ('int f(void *p,int __seg_gs *q){return p==q;}', 'disjoint address spaces'),
    'conditional': ('void *f(int x,void *p,int __seg_gs *q){return x?p:q;}', 'disjoint address spaces'),
    'qual_pair': ('int __seg_fs __seg_gs *p;', 'conflicting x86 named address spaces'),
    'through_typedef': ('typedef int __seg_gs gs; gs __seg_fs *p;', 'conflicting x86 named address spaces'),
    'local': ('void f(void){int __seg_gs x; (void)x;}', 'object declarations are unsupported'),
    'global': ('extern int __seg_gs x;', 'object declarations are unsupported'),
    'array': ('int __seg_gs (*p)[2];', 'named address space arrays are unsupported'),
    'atomic': ('_Atomic int __seg_gs *p;', 'atomic access'),
    'builtin_atomic': ('int f(int __seg_gs *p){return __atomic_load_n(p,0);}', 'atomic access'),
    'memory_builtin': ('void f(void *x,void __seg_fs *y){__builtin_memcpy(x,y,3);}', 'disjoint address spaces'),
    'overflow': ('int f(int __seg_gs *p){return __builtin_add_overflow(1,2,p);}', 'overflow result'),
    'asm': ('void f(int __seg_gs *p){asm volatile(""::"m"(*p):"memory");}', 'inline assembly operands'),
    'attribute': ('int __attribute__((address_space(256))) *p;', 'address_space attribute is unsupported'),
}


def main():
    if platform.machine() != 'x86_64' or sys.platform != 'linux':
        return 77
    air = Path(sys.argv[1]).resolve(); gcc = sys.argv[2] if len(sys.argv)>2 else os.environ.get('CC','gcc')
    objdump = os.environ.get('OBJDUMP','objdump')
    with tempfile.TemporaryDirectory() as td:
        d=Path(td); c=d/'code.c'; host=d/'host.c'
        c.write_text(SOURCE);host.write_text(HOST)
        asm=d/'readable.s'; cir=d/'code.cir'
        sp.run([air,'-std=gnu23','--emit-cir',c,'-o',cir],check=True)
        ct=cir.read_text()
        for seg in ('fs','gs'):
            assert re.search(fr'load .*__seg_{seg}',ct) and re.search(fr'store .*__seg_{seg}',ct)
        sp.run([air,'-std=gnu23','-S','-O2',c,'-o',asm],check=True)
        results=[]
        for flags in (['-O0'],['-O2'],['-O2','--air-schedule=fast'],['-O2','--air-schedule=full']):
            mode=[]
            for cc,ff,tag in [(air,flags,'air'),(gcc,flags[:1],'gcc')]:
                o=d/f'{tag}.o'; exe=d/tag
                sp.run([cc,'-std=gnu23',*ff,'-c',c,'-o',o],check=True)
                x=sp.check_output([objdump,'-d',o],text=True)
                for name,seg in [('read_fs_only','fs'),('fs_store_asm_only','fs'),('same_as_aiwnios_gs','gs'),('narrow_gs','gs')]:
                    body=re.search(fr'<{name}>:\n(.*?)(?:\n\n|\Z)',x,re.S).group(1)
                    assert f'%{seg}:' in body,(cc,ff,name,body)
                sp.run([gcc,'-O2',host,o,'-o',exe],check=True)
                r=sp.run([exe],capture_output=True,timeout=10)
                if r.returncode==77:
                    print(r.stderr.decode(),file=sys.stderr)
                    return 77
                assert r.returncode==0,(cc,ff,r.returncode,r.stdout,r.stderr)
                mode.append(r.stdout)
            assert mode[0]==mode[1]
            results.append(mode[0])
        assert len(set(results))==1 and results[0].startswith(b'segments ')
        for name,(source,diag) in BAD.items():
            c.write_text(source)
            r=sp.run([air,'-std=gnu23','-fsyntax-only',c],capture_output=True,text=True)
            assert r.returncode and diag in r.stderr,(name,r.returncode,r.stderr)
        print(f'4 AIR/GCC runtime comparisons, 127 GS rows each, FS read-only, {len(BAD)} rejected unsafe/unimplemented forms')
    return 0


if __name__=='__main__':
    sys.exit(main())
