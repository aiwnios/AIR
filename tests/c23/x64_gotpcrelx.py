"""Experimental native GOTPCRELX relocation correctness and code-shape oracle."""
import os,platform,shutil,subprocess as sp,sys
from tempfile import TemporaryDirectory
from pathlib import Path as P
if platform.system()!='Linux' or platform.machine() not in ('x86_64','amd64') or not all(shutil.which(x) for x in ('readelf','objdump','as')):
    sys.exit(77)
temp=TemporaryDirectory()
d=P(temp.name)
cc=P(sys.argv[1]).resolve()
host=sys.argv[2] if len(sys.argv)>2 and sys.argv[2] else shutil.which('gcc')
if not host:sys.exit(77)
src=d/'ref.c';src.write_text(r'''
extern long shared[16];
extern long callee(long);
extern long absent __attribute__((weak));
extern long absentfn(long) __attribute__((weak));
__attribute__((visibility("hidden"))) long hidden=97;
static long local=103;
extern _Thread_local long tls;
long *addr(void){return &shared[7];}
long get(void){return shared[7];}
void set(long x){shared[7]=x;}
long (*fnaddr(void))(long){return callee;}
long weakok(void){return (&absent==0)*3+(&absentfn==0)*5;}
long private_values(void){return hidden+local;}
long *private_local(void){return &local;}
long *private_hidden(void){return &hidden;}
long tls_value(void){return tls;}
''')
impl=d/'impl.c';impl.write_text(r'''
long shared[16]={ [7]=33 };
long callee(long x){return x*6;}
_Thread_local long tls=47;
''')
oracle=d/'main.c';oracle.write_text(r'''
#include <stdio.h>
extern long *addr(void),get(void),weakok(void),private_values(void),tls_value(void);
extern void set(long);
extern long (*fnaddr(void))(long);
extern long *private_local(void),*private_hidden(void);
#ifdef INTERPOSE
long shared[16]={ [7]=77 };
long callee(long x){return x*11;}
_Thread_local long tls=29;
#define V 77
#define R 55
#define T 29
#else
extern long shared[16];
#define V 33
#define R 30
#define T 47
#endif
int main(void){
 if(addr()!=&shared[7]||get()!=V||fnaddr()(5)!=R||
    weakok()!=8||private_values()!=200||*private_local()!=103||*private_hidden()!=97||tls_value()!=T)return 1;
 set(123);if(shared[7]!=123||get()!=123)return 2;
 printf("verified %d %d %d\n",V,R,T);
 return 0;
}
''')
def cmd(args,env=None,file=None):
 p=sp.run(list(map(str,args)),cwd=d,env=env,capture_output=True,text=True)
 if file:(d/file).write_text(p.stdout+p.stderr)
 assert p.returncode==0,(args,p.returncode,p.stdout,p.stderr)
 return p.stdout
off={**os.environ,'AIR_EXPERIMENTAL_C_GOTPCRELX':'0'}
on={**os.environ,'AIR_EXPERIMENTAL_C_GOTPCRELX':'1'}
for tier in ('-O2','-O3','-O3-aggressive'):
 for debug in ((),('-g',)):
  for assembler in ('-fintegrated-as','-fno-integrated-as'):
   for pic in ('-fPIC','-fPIE','-fno-pic'):
    tag=f'{tier[1:]}-{int(bool(debug))}-{assembler[2:]}-{pic[2:]}'
    flags=[tier,*debug,assembler,pic,'-c']
    old=d/f'{tag}.baseline.o';veto=d/f'{tag}.veto.o';new=d/f'{tag}.got.o'
    cmd([cc,*flags,src,'-o',old],{k:v for k,v in off.items() if k!='AIR_EXPERIMENTAL_C_GOTPCRELX'})
    cmd([cc,*flags,src,'-o',veto],off)
    # file names are not inputs; -g may encode executable identity only.
    assert old.read_bytes()==veto.read_bytes(),('default/veto',tag)
    cmd([cc,*flags,src,'-o',new],on)
    rel=cmd(['readelf','-Wr',new],file=f'{tag}.rel')
    ass=cmd(['objdump','-dr','-Mintel',new],file=f'{tag}.asm')
    if pic=='-fno-pic':
      assert old.read_bytes()==new.read_bytes(),('nonpic',tag)
      continue
    for target in ('shared','callee','absent','absentfn'):
      assert any('R_X86_64_REX_GOTPCRELX' in l and target in l.split() for l in rel.splitlines()),(tag,target,rel)
    assert not any('R_X86_64_REX_GOTPCRELX' in l and (' hidden ' in l or ' tls ' in l or ' local ' in l) for l in rel.splitlines()),tag
    # Link and execute original -fPIC objects in PIE, fixed executables and
    # DSO under actual external symbol preemption.
    for ld in ('-pie','-no-pie'):
      exe=d/f'{tag}-{ld[1:]}'
      cmd([host,ld,oracle,impl,new,'-o',exe])
      assert cmd([exe])=='verified 33 30 47\n'
      linked=cmd(['objdump','-d','-Mintel','--disassemble=addr',exe],file=f'{tag}-{ld[1:]}.asm')
      # GNU ld uses LEA for PIE, and may relax to a signed immediate
      # in a fixed-address executable. Neither requires a GOT load.
      assert 'QWORD PTR [rip' not in linked,(tag,ld,linked)
      if ld=='-pie':assert '<shared' in linked and 'lea' in linked,(tag,ld,linked)
    if pic=='-fPIC':
      lib=d/f'lib{tag}.so'
      cmd([host,'-fPIC','-shared',impl,new,'-o',lib])
      for interpose in (False,True):
        exe=d/f'{tag}-preempt-{int(interpose)}'
        cmd([host,'-fPIE','-pie',*(['-DINTERPOSE','-rdynamic'] if interpose else []),oracle,lib,'-Wl,-rpath,'+str(d),'-o',exe])
        assert cmd([exe])==('verified 77 55 29\n' if interpose else 'verified 33 30 47\n')
    print(tag,'pass',flush=True)

# The fast schedule intentionally does not attest f.is_aot. Both the
# default -O0 path and the explicit fast schedule must keep the original
# pointer cells even when the experiment was requested.
for opts in (['-O0'],['-O3','--air-schedule=fast']):
  for assembler in ('-fintegrated-as','-fno-integrated-as'):
    for pic in ('-fPIC','-fPIE'):
      cmd([cc,*opts,assembler,pic,'-c',src,'-o',veto],off)
      cmd([cc,*opts,assembler,pic,'-c',src,'-o',new],on)
      assert veto.read_bytes()==new.read_bytes(),(opts,assembler,pic)
      exe=d/'fast'
      cmd([host,'-pie',oracle,impl,new,'-o',exe])
      assert cmd([exe])=='verified 33 30 47\n'
