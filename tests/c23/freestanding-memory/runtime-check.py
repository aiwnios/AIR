"""Archive/explicit-builtin integration test. The host control is a separate process."""
from pathlib import Path
import tempfile,re,subprocess as sp,sys
D=Path(__file__).parent

def run(*a,dir,check=True):
 p=sp.run(a,cwd=dir,stdout=sp.PIPE,stderr=sp.PIPE)
 if check and p.returncode:raise RuntimeError((' '.join(map(str,a)),p.returncode,p.stderr[-1500:]))
 return p
def und(s):return {l.split()[-1] for l in s.decode().splitlines() if l.strip()}
def main(air,host,archive):
 with tempfile.TemporaryDirectory() as tmp:
  def cmd(*a,**kw):return run(*a,dir=tmp,**kw)
  def compile(cc,src,out,*opts):
   cmd(cc,'-O2','-fno-builtin','-fno-stack-protector',*opts,'-c',str(src),'-o',out)
  compile(host,D/'runtime_oracle.c','oracle.o')
  cmd(host,D/'host-start.c','oracle.o','-o','oracle')
  gold=cmd('./oracle').stdout;assert len(gold)==8
  cmd(host,'-c',D/'bare-start.s','-o','start.o')
  syms={'memcpy','memmove','memcmp','memset','strlen','memchr','strcmp','strncmp'}
  cmd(air,'-ffreestanding','-c',D/'runtime_oracle.c','-o','plain.o','-O2','-fno-builtin')
  assert und(cmd('nm','-u','plain.o').stdout)==syms
  for tag,opts in [('plain',['-fno-builtin']),('builtin',['-DEXPLICIT','-fno-builtin','--air-freestanding-memory'])]:
   compile(air,D/'runtime_oracle.c',tag+'.o','-ffreestanding',*opts)
   assert und(cmd('nm','-u',tag+'.o').stdout)==syms,(tag,cmd('nm','-u',tag+'.o').stdout)
   linkopts=[archive] if tag=='plain' else ['-ffreestanding','--air-freestanding-memory']
   cmd(air,'-nostdlib','-static','-no-pie','-Wl,-e,_start','start.o',tag+'.o',*linkopts,'-o',tag)
   assert und(cmd('nm','-u',tag).stdout)==set()
   text=cmd('readelf','-l',tag).stdout
   assert b'INTERP' not in text and b'DYNAMIC' not in text
   assert cmd('./'+tag).stdout==gold
  # Cross-TU aggregate assignment: the frontend itself requests memmove.
  # No user declaration or explicit builtin in the assignment translation unit.
  big='struct B {unsigned char a[513];};'
  (Path(tmp)/'aggregate.c').write_text(big+'void assign(struct B*d,const struct B*s){*d=*s;}')
  (Path(tmp)/'use.c').write_text(big+"""
extern void assign(struct B*,const struct B*);
static struct B d,s;
int run(unsigned long*out){for(int i=0;i<513;i++)s.a[i]=(unsigned char)(i*13+1);
 assign(&d,&s); for(int i=0;i<513;i++)if(d.a[i]!=s.a[i])return 31;*out=513;return 0;}
""")
  compile(air,'aggregate.c','aggregate.o','-ffreestanding','--air-freestanding-memory')
  assert und(cmd('nm','-u','aggregate.o').stdout)=={'memmove'}
  compile(host,'use.c','use.o','-ffreestanding')
  cmd(air,'-ffreestanding','--air-freestanding-memory','-nostdlib','-static','-no-pie',
      '-Wl,-e,_start','start.o','use.o','aggregate.o','-o','aggregate')
  assert cmd('./aggregate').stdout==(513).to_bytes(8,'little')
  # Replace memcpy while also requiring another member from the *same*
  # archive. A single object with strong definitions for all would fail.
  (Path(tmp)/'override.c').write_text("""
typedef unsigned long Z;
static int calls;
void *memcpy(void*d,const void*s,Z n){volatile unsigned char*o=d;const volatile unsigned char*p=s;
 for(Z j=0;j<n;j++)o[j]=p[j];calls++;return d;}
extern Z strlen(const char *);
static volatile char text[6]={'h','e','l','l','o',0};
int run(Z*out){unsigned char p[6];Z n=strlen((const char*)text);
 if(memcpy(p,(const void*)text,n+1)!=p||n!=5||p[4]!='o'||calls!=1)return 1;*out=7;return 0;}
""")
  compile(host,'override.c','override.o','-ffreestanding')
  cmd(air,'-ffreestanding','--air-freestanding-memory','-nostdlib','-static','-no-pie',
      '-Wl,-e,_start','start.o','override.o','-o','override')
  assert cmd('./override').stdout==bytes([7])+bytes(7)
  assert not und(cmd('nm','-u','override').stdout)
  for extra in [[],['-ffreestanding','-mgeneral-regs-only'],['-ffreestanding','-mabi=ms']]:
   q=cmd(air,*extra,'--air-freestanding-memory','-c',D/'runtime_oracle.c','-o','invalid.o',check=False)
   assert q.returncode and b'freestanding-memory' in q.stderr,(extra,q.stderr)
  print('host-libc vs AIRcc/nostdlib digest',gold.hex(),'; all eight symbols used; override preserved')
if __name__=='__main__':main(*sys.argv[1:])
