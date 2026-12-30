"""Private memcpy reads: unaligned source, intervening writes and no escaped home."""
from pathlib import Path
import os, subprocess as sp, sys, tempfile
cc, host = sys.argv[1:]
flag = '--air-c-private-scalar-snapshot'
code = r'''
typedef unsigned U;
extern void alter(unsigned char *);
extern void escape(U *);
__attribute__((noinline)) U same(const unsigned char *p) {
  U v;
  __builtin_memcpy(&v,p,sizeof v);
  return v;
}
__attribute__((noinline)) U modified(unsigned char *p) {
  U v;
  __builtin_memcpy(&v,p,sizeof v);
  alter(p);
  return v;
}
__attribute__((noinline)) U exposed(const unsigned char *p) {
  U v;
  __builtin_memcpy(&v,p,sizeof v);
  escape(&v);
  return v;
}
__attribute__((noinline)) U two_reads(unsigned char *p) {
  U v;
  __builtin_memcpy(&v,p,sizeof v);
  U a=v;
  alter(p);
  return a^v;
}
'''
driver = r'''
extern int printf(const char *,...);
void alter(unsigned char *p){for(int i=0;i<4;i++)p[i]^=i+5;}
void escape(unsigned *p){*p=0x789abc;}
extern unsigned same(const unsigned char *),modified(unsigned char *),exposed(const unsigned char *),two_reads(unsigned char *);
int main(void){unsigned char p[16]={19,65,21,49,82,52,84,53,98,25,172,212};
for(int i=0;i<8;i++){unsigned a=same(p+i), b=modified(p+i), c=exposed(p+i), d=two_reads(p+i);
printf("%u %u %u %u\n",a,b,c,d);}return 0;}
'''
with tempfile.TemporaryDirectory() as td:
    d = Path(td); src=d/'input.c'; main=d/'main.c'; obj=d/'input.o'; app=d/'app'
    src.write_text(code); main.write_text(driver)
    sp.run([host,'-O2',src,main,'-o',app],check=True)
    ref=sp.check_output([app])
    for tier in ('-O2','-O3'):
        receipts=[]
        for flags in ([],[flag,'--no-air-c-private-scalar-snapshot'],[flag]):
            r=sp.run([cc,tier,*flags,'-c',src,'-o',obj],env={**os.environ,'AIR_SROA_TRACE':'1'},text=True,check=True,capture_output=True)
            receipts.append((obj.read_bytes(),r.stderr))
            sp.run([host,main,obj,'-o',app],check=True)
            assert sp.check_output([app])==ref
        assert receipts[0][0]==receipts[1][0]
        if sys.platform.startswith('linux') and os.uname().machine=='x86_64':
            assert 'private-snapshot same n=1' in receipts[2][1], receipts[2][1]
            assert 'private-snapshot exposed ' not in receipts[2][1]
