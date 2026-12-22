#!/usr/bin/env python3
"""MOVNTDQ has an aligned destination, an exact 16-byte width, and no implicit fence."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

UNIT = r'''
#if !__has_builtin(__builtin_ia32_movntdq)
#error movntdq not advertised in an SSE2 build
#endif
typedef long long V __attribute__((vector_size(16)));
__attribute__((noinline)) void store_nt(void *destination,V value){
  __builtin_ia32_movntdq(destination,value);
}
__attribute__((noinline)) void fence(void){__asm__ volatile("sfence" ::: "memory");}
__attribute__((noinline)) void once(V *p,V *q,unsigned *n){
  __builtin_ia32_movntdq(p+(*n)++,*q);
  __asm__ volatile("sfence" ::: "memory");
}
'''
HOST = r'''
typedef long long V __attribute__((vector_size(16)));
extern void store_nt(void *,V),fence(void),once(V*,V*,unsigned*);
int main(void){
  _Alignas(64) V storage[4]={{29,37},{43,53},{61,71},{79,83}};
  V x={0x135799aaeb0a7fLL,0x793f52b126de61LL};
  store_nt(storage+1,x);
  fence();
  if(storage[0][0]!=29||storage[0][1]!=37||storage[1][0]!=x[0]||storage[1][1]!=x[1]||
     storage[2][0]!=61||storage[2][1]!=71||storage[3][0]!=79||storage[3][1]!=83)return 1;
  unsigned n=2;once(storage,storage+1,&n);
  return n!=3||storage[2][0]!=x[0]||storage[2][1]!=x[1]||storage[3][0]!=79;
}
'''


def main():
    if sys.platform != 'linux' or platform.machine() not in ('x86_64','amd64'):
        return 77
    air,gcc=(str(Path(x).resolve()) for x in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='air-movntdq-') as name:
        w=Path(name); (w/'unit.c').write_text(UNIT);(w/'host.c').write_text(HOST)
        def run(*cmd,**kw): return sp.run(cmd,cwd=w,check=True,timeout=30,**kw)
        for opt in ('-O0','-O2'):
            for id,cc in (('a',air),('g',gcc)):
                for src in ('unit','host'):
                    run(cc,'-std=gnu11',opt,'-c',src+'.c','-o',id+src+'.o')
            for obj,host in (('a','g'),('g','a')):
                run(gcc,obj+'unit.o',host+'host.o','-o','program')
                run(w/'program')
        asm=sp.check_output(('objdump','-dr','aunit.o'),cwd=w,text=True)
        funct=asm.split('<store_nt>:',1)[1].split('<fence>:',1)[0]
        assert re.search(r'\bmovntdq\b',funct) and not re.search(r'\bsfence\b',funct),funct
        assert len(re.findall(r'\bmovntdq\b',asm))==2,asm
        bads=(
            'void bad(void) { __builtin_ia32_movntdq(0,0); }',
            'typedef int X __attribute__((vector_size(16))); void bad(X *p,X a){__builtin_ia32_movntdq(p,a);}',
            'typedef unsigned long long X __attribute__((vector_size(16))); void bad(void *p,X a){__builtin_ia32_movntdq(p,a);}',
            'typedef long long X __attribute__((vector_size(16))); void bad(const X *p,X a){__builtin_ia32_movntdq(p,a);}',
        )
        for code in bads:
            (w/'bad.c').write_text(code)
            b=sp.run((air,'-std=gnu11','-c','bad.c','-o','bad.o'),cwd=w,capture_output=True,text=True,timeout=30)
            assert b.returncode and 'movntdq requires' in b.stderr and not (w/'bad.o').exists(),b.stderr
        (w/'probe.c').write_text('#if __has_builtin(__builtin_ia32_movntdq)\n#error SSE2 off\n#endif\n')
        run(air,'-std=gnu11','-mno-sse2','-fsyntax-only','probe.c')
        (w/'bad.c').write_text(bads[0])
        b=sp.run((air,'-std=gnu11','-mno-sse2','-c','bad.c','-o','bad.o'),cwd=w,capture_output=True,text=True,timeout=30)
        assert b.returncode and 'movntdq requires SSE2' in b.stderr and not (w/'bad.o').exists(),b.stderr
    return 0

if __name__=='__main__':
    sys.exit(main())
