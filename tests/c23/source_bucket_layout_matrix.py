#!/usr/bin/env python3
"""Four-arm source-hint × bucket placement integration gate."""
import ast,os,re,shutil,subprocess as sp,sys,tempfile
from pathlib import Path
cc,host=map(os.path.abspath,sys.argv[1:3])
source_tests=Path(__file__).resolve().with_name("source_heat_hints.py")
if not all(shutil.which(x) for x in ("objdump","readelf")):sys.exit(77)
def run(*a,**kw):
 p=sp.run(a,text=True,capture_output=True,**kw)
 if p.returncode:raise AssertionError((a,p.returncode,p.stdout,p.stderr))
 return p
# Reuse exact already validated source and independent host expected results.
m=ast.parse(source_tests.read_text())
vals={}
for node in m.body:
 if isinstance(node,ast.Assign) and isinstance(node.targets[0],ast.Name) and node.targets[0].id in ('source','host_source','cases'):
  vals[node.targets[0].id]=ast.literal_eval(node.value)
arms={
 '00':['--no-air-source-heat-hints','--no-air-x64-bucket-layout'],
 '10':['--air-source-heat-hints','--no-air-x64-bucket-layout'],
 '01':['--no-air-source-heat-hints','--air-x64-bucket-layout'],
 '11':['--air-source-heat-hints','--air-x64-bucket-layout']}
summary=[]
with tempfile.TemporaryDirectory() as tmp:
 os.chdir(tmp);Path('probe.c').write_text(vals['source']);Path('host.c').write_text(vals['host_source'])
 for pred,truth,_,_ in vals['cases']:
  defines=f'-DPRED={pred}'
  for lv in ('-O0','-O1','-O2','-O3','-O3-aggressive'):
   off=None
   for mode,fl in arms.items():
    obj=f'{mode}.o';run(cc,lv,defines,*fl,'-c','probe.c','-o',obj)
    run(host,f'-DTRUTH={truth}','host.c',obj,'-o','run');run('./run')
    if mode=='00':off=Path(obj).read_bytes()
    if lv=='-O0':assert off==Path(obj).read_bytes(),(pred,lv,mode)
    if mode=='10':
     run(cc,lv,defines,'-c','probe.c','-o','default.o')
     assert Path(obj).read_bytes()==Path('default.o').read_bytes(),(pred,lv)
    summary.append([pred,lv,mode])
  print('four arms checked',pred,flush=True)
 # O0/no-hint/no-veto object parity already tested above and corpus tests below.
 # Cross-target and debug/unwind preserve existing source hint behavior.
 for target in ['aarch64','riscv64']:
  for source in [0,1]:
   fl=arms[f'{source}0'][0];args=['-O2','-ffreestanding',f'--target={target}','-DPRED=__builtin_expect(!!x,1)',fl,'-S','probe.c']
   for bit in (0,1):run(cc,*arms[f'{source}{bit}'][1:],*args,'-o',f'{bit}.s')
   assert Path('0.s').read_bytes()==Path('1.s').read_bytes(),target
 for flags in [['-g'],['-fasynchronous-unwind-tables']]:
  for source in (0,1):
   for bit in (0,1):
    run(cc,'-O2','-DPRED=__builtin_expect(!!x,1)',*flags,*arms[f'{source}{bit}'],'-c','probe.c','-o',f'{bit}.o')
   assert Path('0.o').read_bytes()==Path('1.o').read_bytes(),flags
 for flags in [['-g'],['-fasynchronous-unwind-tables']]:
  for bit in (0,1):
   run(cc,'-O2','-DPRED=__builtin_expect(!!x,1)','--air-icache-layout',*flags,*arms[f'1{bit}'],'-c','probe.c','-o',f'{bit}.o')
  assert Path('0.o').read_bytes()==Path('1.o').read_bytes(),flags
 run(cc,'-O2','-DPRED=__builtin_expect(!!x,1)','--air-x64-bucket-layout','--no-air-x64-bucket-layout','-c','probe.c','-o','veto.o')
 run(cc,'-O2','-DPRED=__builtin_expect(!!x,1)','-c','probe.c','-o','ordinary.o')
 assert Path('veto.o').read_bytes()==Path('ordinary.o').read_bytes()
 # Explicit nonnative x64 body and section: bucket is not permitted.
 Path('abi.c').write_text('''__attribute__((ms_abi,noinline)) int probe(int x){if(__builtin_expect(x>0,0))return x+11;return x*2-3;}''')
 Path('hostabi.c').write_text('''extern int __attribute__((ms_abi)) probe(int);int main(void){for(int i=-100;i<100;i++)if(probe(i)!=(i>0?i+11:i*2-3))return 1;return 0;}''')
 for source in (0,1):
  for bit in (0,1):
   obj=f'{bit}.o';run(cc,'-O2',*arms[f'{source}{bit}'],'-c','abi.c','-o',obj)
   run(host,'hostabi.c',obj,'-o','a.out');run('./a.out')
  assert Path('0.o').read_bytes()==Path('1.o').read_bytes()
 # PGO contradicts a real source edge: compile the SAME trained source under
 # four arms; measured branch counts must prevail. Function-only TU avoids
 # unrelated section hypotheses for unobserved definitions.
 Path('profile.c').write_text('''extern int left(int),right(int);__attribute__((hot,noinline)) int pick(int x){if(__builtin_expect(!!x,0))return left(x)+11;return right(x)+13;}''')
 Path('train.c').write_text('''extern int pick(int);int left(int x){return x+18;}int right(int x){return x+55;}int main(void){for(int i=1;i<=2000;i++)if(pick(i)!=i+29)return 1;return 0;}''')
 prof=os.path.abspath('profile.airpgo')
 run(cc,'-O2',f'-fprofile-generate={prof}','-c','profile.c','-o','gen.o')
 run(host,'-c','train.c','-o','train.o');run(cc,f'-fprofile-generate={prof}','gen.o','train.o','-o','train');run('./train')
 assert Path(prof).stat().st_size>0
 for mode,fl in arms.items():
  obj=f'profile{mode}.o';flags=['-O2',f'-fprofile-use={prof}',*fl]
  m=run(cc,*flags,'-c','profile.c','-o',obj,env={**os.environ,"AIR_PGO_TRACE":"1"});assert 'matched=1' in m.stderr,m.stderr
  run(host,'train.o',obj,'-o','train2');run('./train2')
  d=run('objdump','-dr','--disassemble=pick',obj).stdout
  order=re.findall(r'R_X86_64_\w+\s+(left|right)\b',d)
  print('PGO',mode,order,m.stderr.strip(),flush=True)
  assert order==['left','right'],(mode,order)
 for a,b in [('00','10'),('01','11')]:assert Path(f'profile{a}.o').read_bytes()==Path(f'profile{b}.o').read_bytes()
 print('PGO source enabled/disabled byte parity with each bucket mode; hot measured direction wins',flush=True)
 print('PASS',len(summary),'native semantic arm checks; default/O0 parity, ABI/debug/unwind/cross-target and contradictory measured PGO.',flush=True)
