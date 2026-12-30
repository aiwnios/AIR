import platform,shutil,subprocess as sp,sys
from tempfile import TemporaryDirectory
from pathlib import Path as P
if platform.system()!='Linux' or platform.machine() not in ('x86_64','amd64') or not shutil.which('readelf'):
    sys.exit(77)
temp=TemporaryDirectory()
d=P(temp.name)
cc=P(sys.argv[1]).resolve()
host=sys.argv[2] if len(sys.argv)>2 and sys.argv[2] else shutil.which('gcc')
if not host:sys.exit(77)
src=d/'tls_alias.c';src.write_text(r'''
extern _Thread_local long e;
static _Thread_local long l;
long *addr_l(void){return &l;}
long *addr_e(void){return &e;}
/* A normal pointer may alias TLS in the same thread. Neither AIR_SEG_STORE
 * nor AIR_SEG_LOAD may evade ordinary memory dependencies. */
long work(long *p,long *q,long x,int flag){
 long a=e,b=l;
 if(flag){*p=x;e+=3;}
 else {l+=5;*q=x;}
 long c=e,d=l;
 *p+=2;
 if(flag) *q+=4; else e+=7;
 return a+2*b+3*c+5*d+7*e+11*l;
}
''')
main=d/'driver.c';main.write_text(r'''
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
_Thread_local long e;
extern long *addr_l(void),*addr_e(void);
extern long work(long*,long*,long,int);
static void *worker(void *p){
 long l0,e0,x,v;
 long *l=addr_l(),*ep=addr_e();
 if(ep!=&e)return (void*)1;
 int id=(int)(uintptr_t)p;
 for(int a=0;a<2;a++)for(int b=0;b<2;b++)for(int flag=0;flag<2;flag++)
  for(int n=0;n<100;n++){
   l0=id+n;e0=id*5+n*3;x=id-n*7;
   *l=l0;e=e0;
   long ue=e0,ul=l0,*rp=a?&ue:&ul,*rq=b?&ue:&ul;
   if(flag){*rp=x;ue+=3;}else{ul+=5;*rq=x;}
   long c=ue,dd=ul;*rp+=2;
   if(flag)*rq+=4;else ue+=7;
   v=e0+2*l0+3*c+5*dd+7*ue+11*ul;
   if(work(a?ep:l,b?ep:l,x,flag)!=v||*l!=ul||e!=ue)return (void*)2;
  }
 return 0;
}
int main(void){
 pthread_t t[8];for(int i=0;i<8;i++)if(pthread_create(t+i,0,worker,(void*)(uintptr_t)i))return 1;
 for(int i=0;i<8;i++){void *x;if(pthread_join(t[i],&x)||x)return 2;}
 puts("TLS alias+threads: verified");return 0;
}
''')
def cmd(args,cwd=d):
 p=sp.run(list(map(str,args)),cwd=cwd,capture_output=True,text=True);assert p.returncode==0,(args,p.returncode,p.stdout,p.stderr);return p.stdout
for tier in ('-O0','-O2','-O3','-O3-aggressive'):
 for debug in ((),('-g','-fno-omit-frame-pointer')):
  for pic in ('-fPIE','-fPIC'):
   for ass in ('-fintegrated-as','-fno-integrated-as'):
    tag=f'{tier[1:]}-{int(bool(debug))}-{pic[2:]}-{ass[2:]}'
    obj=d/f'{tag}.o'; exe=d/f'{tag}.exe'
    flags=[tier,*debug,pic,ass]
    cmd([cc,*flags,'-c',src,'-o',obj])
    rel=cmd(['readelf','-Wr',obj]);(d/f'{tag}.rel').write_text(rel)
    # Fast schedule and PIC retain general-dynamic addressing. Otherwise
    # PIE uses local-exec for the local variable and initial-exec for e.
    models=('R_X86_64_TPOFF32','R_X86_64_GOTTPOFF','R_X86_64_TLSGD')
    expect={models[2]} if tier=='-O0' or pic=='-fPIC' else set(models[:2])
    assert {m for m in models if m in rel}==expect,tag
    cmd([host,'-fPIE','-pie','-pthread',main,obj,'-o',exe])
    assert cmd([exe])=='TLS alias+threads: verified\n',tag
    if pic=='-fPIC':
     lib=d/f'lib{tag}.so';cmd([host,'-fPIC','-shared',obj,'-o',lib]);cmd([host,'-fPIE','-pie','-pthread','-rdynamic',main,lib,'-Wl,-rpath,'+str(d),'-o',exe]);assert cmd([exe])=='TLS alias+threads: verified\n',tag
    print(tag,'pass',flush=True)
