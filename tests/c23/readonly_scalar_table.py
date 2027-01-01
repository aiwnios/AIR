"""x64 SysV AOT structural + differential test for big readonly integer array loads.
Argument: stock/candidate aircc binary, compatible host C compiler. Linux/binutils.
All executed accesses are in bounds. OOB/boundary-only examples are compile-only.
"""
import pathlib as P,subprocess as S,sys,re,tempfile
U=[337+53*j for j in range(160)]
src=r'''
typedef unsigned int U;typedef signed char I8;
static const U palette[160]={VALUES};
static const I8 signed_bytes[160]={[117]=-102};
static const unsigned short step[160]={[79]=63547};
static const unsigned long long wide_table[160]={[159]=0x1234567887654321ULL};
static const _Bool flags[160]={[67]=1};
static const volatile U voltab[160]={[79]=123};
static const _Atomic(U) atab[160]={[79]=127};
static U mutable_table[160]={[119]=41};
static const U sect[160] __attribute__((section(".user_ro")))={[79]=212};
static const _Thread_local U tls[160]={[79]=213};
const U external_data[160]={[79]=217};
__attribute__((weak)) const U weak_data[160]={[79]=218};
static const U alias_data[160]={[79]=223};
extern const U data_alias[160] __attribute__((alias("alias_data")));
static U holder;struct pair{const U *p;U x;};
static const struct pair rel[90]={[79]={&holder,231}};
U p0(void){return palette[0];}U plast(void){return palette[159];}
U pconst(U x){U idx=19u;idx+=7u;U offset=idx%9u*8u;return x+palette[offset+3u];}
int psigned(void){return signed_bytes[117];}
U pstep(void){return step[79];}
unsigned long long pwide(void){return wide_table[159];}
U pbool(void){return flags[67];}
U dyn(U n){return palette[n%160];}
U join(U k){U a=3;if(k)a=7;return palette[a];}
U loop(U n){U a=3;for(U i=0;i<n;++i)a=(a+7)%160;return palette[a];}
U vol(void){return voltab[79];}U atom(void){return atab[79];}
U mut(U n){mutable_table[119]+=n;return mutable_table[119];}
U sectread(void){return sect[79];}U tlsread(void){return tls[79];}
U extread(void){return external_data[79];}U weakread(void){return weak_data[79];}
U aliasread(void){return alias_data[79];}U relread(void){return rel[79].x;}
extern void change(U*);U escaped(void){U i=3;change(&i);return palette[i];}
U not_read(U enable){return enable?palette[159]:0;}
'''.replace('VALUES',','.join(map(str,U)))
driver=r'''
#include <assert.h>
typedef unsigned U;U p0(void),plast(void),pconst(U),pbool(void),pstep(void),dyn(U),join(U),loop(U),vol(void),atom(void),mut(U),sectread(void),tlsread(void),extread(void),weakread(void),aliasread(void),relread(void),escaped(void),not_read(U);
int psigned(void);unsigned long long pwide(void);void change(U*x){*x=149;}
const U weak_data[160]={[79]=4444};
int main(void){assert(p0()==337&&plast()==337+53*159);assert(pconst(15)==15+337+53*67);assert(psigned()==-102&&pstep()==63547&&pbool()==1&&pwide()==0x1234567887654321ULL);for(U i=0;i<1000;i++){assert(dyn(i)==337+53*(i%160));assert(join(i)==337+53*(i?7:3));assert(loop(i)==337+53*((3+7*i)%160));}assert(vol()==123&&atom()==127&&mut(7)==48&&mut(9)==57);assert(sectread()==212&&tlsread()==213&&extread()==217&&weakread()==4444&&aliasread()==223&&relread()==231);assert(escaped()==337+53*149&&not_read(0)==0&&not_read(1)==337+53*159);}
'''
def run(*a,**kw):return S.run(a,check=True,**kw)
def main():
 cc,host=sys.argv[1:3]
 with tempfile.TemporaryDirectory() as td:
  p=P.Path(td);(p/'source.c').write_text(src);(p/'driver.c').write_text(driver)
  run(cc,'-O3','-c',str(p/'source.c'),'-o',str(p/'source.o'));run(host,'-O2','-no-pie',str(p/'driver.c'),str(p/'source.o'),'-o',str(p/'t'));run(str(p/'t'))
  for names,needed in [([('p0','palette'),('plast','palette'),('pconst','palette'),('psigned','signed_bytes'),('pstep','step'),('pwide','wide_table'),('pbool','flags')],False),([('dyn','palette'),('join','palette'),('loop','palette'),('vol','voltab'),('atom','atab'),('mut','mutable_table'),('sectread','sect'),('tlsread','tls'),('extread','external_data'),('weakread','weak_data'),('aliasread','alias_data'),('relread','rel'),('escaped','palette')],True)]:
   for fn,tab in names:
    allasm=S.check_output(['objdump','-drw',str(p/'source.o')],text=True)
    b=re.search(r'^\w+ <'+fn+r'>:\n(.*?)(?=^\w+ <|\Z)',allasm,re.M|re.S);assert b,fn
    hit=bool(re.search(r'R_X86_64_\w+\s+'+re.escape(tab)+r'(?=[+\-\s]|$)',b[1]))
    if needed and fn in ('sectread','extread','weakread') and not hit:
     hit=bool(re.search(r'R_X86_64_\w+\s+\.data\.rel\.ro',b[1])) and bool(re.search(r'\bmov\s+0x[0-9a-f]+\(%r\w+\)',b[1]))
    assert hit==needed,(fn,tab,needed,b[1])
  print("readonly scalar table: executable and relocation controls passed")
if __name__=='__main__':main()
