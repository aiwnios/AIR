#!/usr/bin/env python3
"""Native ASan and typed UBSan runtime checks, not host sanitizer builds."""
import os, shutil, subprocess as sp, sys, tempfile
from pathlib import Path

cc=Path(sys.argv[1]).resolve(); gcc=sys.argv[2] if len(sys.argv)>2 else 'gcc'
# Require the system compiler's compatible libasan runtime.  Never count an
# absent runtime as a successful compiler/diagnostic check.
rt=sp.run([gcc,'-print-file-name=libasan.so'],capture_output=True,text=True)
if rt.returncode or not Path(rt.stdout.strip()).is_file():
    print('system libasan not available');sys.exit(77)
env=dict(os.environ,ASAN_OPTIONS='detect_stack_use_after_return=1:detect_leaks=0:abort_on_error=1')
cases={
 'heap':('address','heap-buffer-overflow','''#include <stdlib.h>
int main(int argc,char **v){int *p=malloc(2*sizeof(int));volatile int i=argc+1;p[i]=1;free(p);return 0;}'''),
 'uaf':('address','heap-use-after-free','''#include <stdlib.h>
int main(void){volatile int *p=malloc(sizeof(int));*p=4;free((void*)p);return *p;}'''),
 'global':('address','global-buffer-overflow','''int a[3]={1,2,3};int main(int n,char **v){volatile int i=n+2;return a[i];}'''),
 'stack':('address','stack-buffer-overflow','''int main(int n,char **v){int a[2]={1,2};volatile int i=n+1;return a[i];}'''),
 'scope':('address','stack-use-after-scope','''int main(void){volatile int *p;{volatile int a[2]={1,2};p=a;}return p[1];}'''),
 'scope_loop':('address,undefined',None,'''int main(void){int r=0;for(int i=0;i<20;i++){volatile int a[2]={i,i+1};if(i==2)continue;if(i==10)break;r+=a[1];}return r!=52;}'''),
 'uar':('address','stack-use-after-return','''static volatile int *saved;__attribute__((noinline)) static void f(void){volatile int a[2]={1,2};saved=a;}int main(void){f();return saved[1];}'''),
 'unreachable':('undefined','unreachable program point','''int main(int n,char **v){if(n==1)__builtin_unreachable();return 0;}'''),
 'vla':('address','dynamic-stack-buffer-overflow','''int main(int n,char **v){int a[n+1];volatile int i=n+1;a[0]=1;return a[i];}'''),
 'alloca':('address','dynamic-stack-buffer-overflow','''int main(int n,char **v){int *a=__builtin_alloca((n+1)*sizeof(int));volatile int i=n+1;a[0]=1;return a[i];}'''),
 'overflow':('undefined','signed integer overflow','''#include <limits.h>
int main(int n,char **v){volatile int x=INT_MAX;return x+n;}'''),
 'divide':('undefined','division by zero','''int main(int n,char **v){volatile int x=n-1;return n/x;}'''),
 'divoverflow':('undefined','signed division overflow','''#include <limits.h>
int main(int n,char **v){volatile int x=INT_MIN, y=-n;return x/y;}'''),
 'shift':('undefined','shift exponent out of range','''int main(int n,char **v){volatile unsigned long k=0x100000000ul;return n<<k;}'''),
 'negative_shift':('undefined','left shift of negative value','''int main(int n,char **v){volatile int x=-n;return x<<1;}'''),
 'null':('undefined','null pointer access','''int main(int n,char **v){int *p=n==1?0:&n;return *p;}'''),
 'align':('undefined','misaligned address','''#include <stdlib.h>
int main(int n,char **v){char *p=malloc(32);volatile int i=n;int *x=(int*)(p+i);*x=7;free(p);return 0;}'''),
 'bounds':('undefined','array index out of bounds','''int main(int n,char **v){int a[2]={1,2};volatile int i=n+1;return a[i];}'''),
 'bool':('undefined','invalid _Bool representation','''int main(void){volatile _Bool b=0;*(volatile unsigned char*)&b=2;return b;}'''),
 'floatcast':('undefined','floating-point value outside integer conversion range','''int main(void){volatile double x=1e30;return (int)x;}'''),
 'floatok':('undefined',None,'''int main(void){volatile double x=-0.5;volatile float y=42.75f;return (unsigned)x!=0||(int)y!=42;}'''),
 'vlabound':('undefined','non-positive variable array bound','''int main(int argc,char **v){volatile int n=argc-1;int a[n];return sizeof(a)!=0;}'''),
 'packed':('address,undefined',None,'''struct __attribute__((packed)) A {char c; int a[2];};
int main(int n,char **v){struct A x={0,{1,2}};int *end=&x.a[2];return x.a[n]!=2||(char*)end!=(char*)&x+sizeof(x);}'''),
 'narrow':('undefined',None,'''int main(void){signed char x=127;x++;return x!=-128;}'''),
 'valid':('address,undefined',None,'''#include <stdlib.h>
static int f(int a,int b,int c,int d,int e,int f,int g,int h){int x[2]={a+h,b+g};return x[0]+x[1]+c+d+e+f;}
int main(void){for(int i=0;i<1000;i++)if(f(1,2,3,4,5,6,7,8)!=36)return 1;int *p=malloc(8);p[0]=2;p[1]=5;int r=p[0]+p[1];free(p);return r!=7;}'''),
 'mixed':('address,undefined',None,'''int f(int n){int *p=__builtin_alloca(8);p[0]=5;{int a[n];for(int i=0;i<n;i++)a[i]=i;int *q=__builtin_alloca(8);q[0]=a[n-1];p[1]=q[0];}return p[0]+p[1];}int main(void){for(int i=0;i<20;i++)if(f(7)!=11)return 1;return 0;}'''),
 'dynamic':('address,undefined',None,'''int f(int n){int r=0;for(int j=0;j<20;j++){int a[n];for(int i=0;i<n;++i)a[i]=i+j;r+=a[n-1];}return r;} int g(int n){int *p=__builtin_alloca(n*sizeof(int));for(int i=0;i<n;i++)p[i]=i;return p[n-1];}int main(void){for(int i=0;i<20;i++)if(f(7)!=310||g(7)!=6)return 1;return 0;}'''),
}
with tempfile.TemporaryDirectory(prefix='air-native-san-') as name:
 d=Path(name); total=0
 for opt in ('-O0','-O2','-O3'):
  for n,(mode,diag,source) in cases.items():
   src=d/(n+'.c');out=d/n;src.write_text(source+'\n')
   result=sp.run([cc,opt,'-fsanitize='+mode,'-fno-sanitize-recover=all',src,'-o',out],capture_output=True,text=True,timeout=60)
   assert result.returncode==0,(opt,n,result.stderr)
   result=sp.run([out],env=env,capture_output=True,text=True,timeout=30)
   if diag:assert result.returncode!=0 and diag in result.stderr,(opt,n,result.returncode,result.stderr)
   else:assert result.returncode==0 and 'runtime error:' not in result.stderr and 'AddressSanitizer' not in result.stderr,(opt,n,result.returncode,result.stderr)
   total+=1
 # Recoverable undefined instrumentation is on by default and can be vetoed.
 src=d/'recover.c';out=d/'recover';src.write_text('#include <limits.h>\nint main(void){volatile int a=INT_MAX,b=1;volatile int c=a+b;return 0;}\n')
 sp.run([cc,'-O2','-fsanitize=undefined',src,'-o',out],check=True)
 r=sp.run([out],env=env,capture_output=True,text=True);assert r.returncode==0 and 'signed integer overflow' in r.stderr,r
 r=sp.run([out],env=dict(env,UBSAN_OPTIONS='halt_on_error=1'),capture_output=True,text=True);assert r.returncode!=0 and 'signed integer overflow' in r.stderr,r
 # Trailing array extension follows GNU defaults; strict level 3 is checked.
 src=d/'flex.c';out=d/'flex';src.write_text('#include <stdlib.h>\nstruct S{int a[1];};int main(void){struct S *s=malloc(sizeof(*s)+8);s->a[2]=3;int r=s->a[2];free(s);return r!=3;}\n')
 sp.run([cc,'-fsanitize=undefined','-fno-sanitize-recover=all',src,'-o',out],check=True)
 sp.run([out],env=env,check=True)
 sp.run([cc,'-fsanitize=undefined','-fno-sanitize-recover=all','-fstrict-flex-arrays=3',src,'-o',out],check=True)
 r=sp.run([out],env=env,capture_output=True,text=True);assert r.returncode!=0 and 'array index out of bounds' in r.stderr,r
 # Public global symbol extent remains the declared size; padding is physical.
 src=d/'obj.c'; src.write_text('int obj[3]={1,2,3};\n')
 out=d/'obj.o';sp.run([cc,'-fsanitize=address','-c',src,'-o',out],check=True)
 symbols=sp.check_output(['readelf','-Ws',out],text=True)
 assert any(l.split()[-1]=='obj' and l.split()[2]=='12' for l in symbols.splitlines() if len(l.split())>=8),symbols
 assert '__asan_register_globals' in symbols
 # Separate native object and link path; sanitizer flags can explicitly be disabled.
 one=d/'one.c';two=d/'two.c';obj=d/'one.o';exe=d/'exe'
 one.write_text('int array[2]={0,1}; int at(int n){return array[n];}\n');two.write_text('int at(int);int main(void){return at(1)!=1;}\n')
 sp.run([cc,'-fsanitize=address,undefined','-c',one,'-o',obj],check=True)
 sp.run([cc,'-fsanitize=address,undefined',obj,two,'-o',exe],check=True)
 sp.run([exe],env=env,check=True)
 sp.run([cc,'-fsanitize=address,undefined','-fno-sanitize=all','-c',one,'-o',obj],check=True)
 assert '__asan_' not in sp.check_output(['readelf','-Ws',obj],text=True)
 assert '__air_ubsan_check' not in sp.check_output(['readelf','-Ws',obj],text=True)
 # GCC-compatible feature macro follows final flags; CLI -U/-D still overrides.
 for flags,expected in [
    ([],None),(['-fsanitize=undefined'],None),
    (['-fsanitize=address'],'1'),(['-fsanitize=address,undefined'],'1'),
    (['-fsanitize=address','-fno-sanitize=address'],None),
    (['-fsanitize=address','-fno-sanitize=all'],None),
    (['-fsanitize=address','-U__SANITIZE_ADDRESS__'],None),
    (['-D__SANITIZE_ADDRESS__=42','-fsanitize=address'],'42')]:
  macros=sp.check_output([cc,*flags,'-dM','-E','-x','c','/dev/null'],text=True)
  found=[line.split()[-1] for line in macros.splitlines() if line.startswith('#define __SANITIZE_ADDRESS__ ')]
  assert found==([] if expected is None else [expected]),(flags,found)
 # Hosted hooks require a SysV translation unit, including syntax/preprocessing.
 for san in ('address','undefined','address,undefined'):
  for stage in ('-E','-fsyntax-only','-c'):
   r=sp.run([cc,'-mabi=ms','-fsanitize='+san,stage,one,'-o',obj],capture_output=True,text=True)
   assert r.returncode!=0 and 'native sanitizers currently require hosted x86-64 SysV C AOT' in r.stderr,(san,stage,r)
 sp.run([cc,'-mabi=ms','-fsanitize=address','-fno-sanitize=all','-c',one,'-o',obj],check=True)
 sp.run([cc,'-mabi=sysv','-fsanitize=address','-c',one,'-o',obj],check=True)
 print(f'{total} native sanitizer checks, ELF size, separate-link, feature macro, ABI and flag-veto checks passed')
