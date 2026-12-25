#!/usr/bin/env python3
"""Large ordinary switch tables: dense, sparse, signed and unsigned keys."""
import argparse,pathlib,re,shutil,subprocess as sp,tempfile
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--clang',default='clang');p.add_argument('--gcc',default='gcc');p.add_argument('--opt',default='opt');p.add_argument('--baseline');a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.gcc,a.opt)):raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
def run(*cmd):
 q=sp.run(cmd,capture_output=True,timeout=120)
 assert q.returncode==0,(cmd,q.returncode,q.stderr.decode(errors='replace'));return q.stdout
def fn(name,ty,keys):
 # Each group shares one destination, ensuring many case records can reference
 # the same CFG block and that repeated destinations aren't duplicate keys.
 body=f'int {name}({ty} x){{switch(x){{\n'
 for k in range(0,len(keys),4):
  body+=''.join(f'case {v}:\n' for v in keys[k:k+4])+f'return {k//4+1};\n'
 return body+'default:return -1;}}\n'
dense=[str(i) for i in range(-172,172)]
sparse=[str((i-512)*1000000007)+'LL' for i in range(1024)]
unsigned=[str(v)+'ULL' for v in sorted([i*12347 for i in range(270)]+[(1<<63)+i*65537 for i in range(270)])]
source=fn('dense','int',dense)+fn('sparse','long long',sparse)+fn('high','unsigned long long',unsigned)
host=r'''
#include <stdio.h>
extern int dense(int),sparse(long long),high(unsigned long long);
int main(void){
 for(int i=-190;i<190;i++)printf("%d\n",dense(i));
 for(int i=-520;i<520;i++){
  long long x=(long long)i*1000000007LL;
  printf("%d %d %d\n",sparse(x),sparse(x-1),sparse(x+1));
 }
 for(unsigned i=0;i<280;i++){
  unsigned long long x=i*12347ULL,y=(1ULL<<63)+i*65537ULL;
  printf("%d %d %d %d\n",high(x),high(x+1),high(y),high(y+1));
 }
}
'''
with tempfile.TemporaryDirectory(prefix='air-large-switch-') as tmp:
 d=pathlib.Path(tmp);s=d/'switch.c';h=d/'host.c';s.write_text(source);h.write_text(host);ll=d/'switch.ll';obj=d/'switch.o';exe=d/'app'
 for tier in ('-O0','-O2','-O3'):
  run(a.gcc,tier,str(s),str(h),'-o',str(exe));oracle=run(str(exe))
  run(a.clang,tier,str(s),str(h),'-o',str(exe));assert run(str(exe))==oracle
  run(cc,tier,'-S','-emit-llvm',str(s),'-o',str(ll));ir=ll.read_text()
  groups=re.findall(r'switch i64[^\[]*\[([^\]]*)\]',ir);counts=sorted(len(re.findall(r'i64 .*?, label %b\d+',x)) for x in groups)
  assert counts==([] if tier=="-O0" else [344,540,1024]),(tier,counts)
  run(a.opt,'-passes=verify','-disable-output',str(ll));run(a.clang,tier,'-c',str(ll),'-o',str(obj))
  for compiler in (a.gcc,a.clang):
   run(compiler,tier,str(h),str(obj),'-o',str(exe));assert run(str(exe))==oracle
  run(cc,tier,'-c',str(s),'-o',str(obj));run(a.gcc,tier,str(h),str(obj),'-o',str(exe));assert run(str(exe))==oracle
  if a.baseline:
   before=obj.read_bytes();run(a.baseline,tier,'-c',str(s),'-o',str(obj));assert obj.read_bytes()==before
  print(tier,'switch tables',counts,'1700 exact oracle rows; LLVM and native',flush=True)
 # Duplicated converted selector keys, GNU range, and oversize. Existing file
 # must remain unchanged on a failed emission.
 for name,bad in [('duplicate','int f(unsigned x){switch(x){case -1:return 1;case 4294967295U:return 2;case 0:return 3;case 2:return 4;}return 0;}'),
                  ('range','int f(int x){switch(x){case 0 ... 2:return 3;case 4:return 4;case 5:return 5;case 6:return 6;}return 0;}'),
                  ('oversize',fn('overflow','int',[str(i) for i in range(4097)]))]:
  s.write_text(bad);ll.unlink(missing_ok=True)
  cmd=[cc,'-O2','-S','-emit-llvm',str(s),'-o',str(ll)]
  q=sp.run(cmd,capture_output=True,timeout=120);assert q.returncode!=0 and not ll.exists(),(name,q.stderr)
  ll.write_bytes(b'old-artifact')
  q=sp.run(cmd,capture_output=True,timeout=120);assert q.returncode!=0 and ll.read_bytes()==b'old-artifact',(name,q.stderr)
  print(name,'rejected atomically:',q.stderr.decode(errors='replace').strip()[-320:],flush=True)
