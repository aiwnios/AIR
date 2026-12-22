"""Focused ELF interop and fail-closed tests for the SysV MEMORY adapter."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

HEADER = """
typedef struct { unsigned char bytes[19]; } Odd;
typedef struct { _Alignas(16) long a; long b,c; } Aligned;
typedef struct { long a,b,c; } Result;
typedef Result (*Func)(Odd,int,Aligned,long);
Result go(Odd,int,Aligned,long);
Result seed(long);
double gp_and_fp(double,Odd,int,float,Aligned,double);
"""
CALLEE = HEADER + """
Result go(Odd o,int k,Aligned b,long late) {
  o.bytes[18] += k;
  b.b += late;
  return (Result){o.bytes[18]+b.b,b.a+b.c,k*2+late};
}
Result seed(long x) { return (Result){x,x+1,x+2}; }
double gp_and_fp(double a,Odd o,int k,float b,Aligned p,double c) {
    return a+c-b+o.bytes[18]+k+p.c;
}
"""
CALLER = HEADER + """
static Func volatile ptr = go;
int main(void) {
  Odd a={0}; a.bytes[18]=29;
  Aligned b={2,4,8};
  Result x=ptr(a,11,b,13);
  if(gp_and_fp(2.5,a,2,1.25f,b,4.0)!=44.25)return 2;
  return x.a!=57 || x.b!=10 || x.c!=35 || a.bytes[18]!=29 || b.b!=4;
}
"""
# C semantics do not force a caller to inspect the machine-level return
# register for a struct; an independent caller checks the psABI RAX guarantee.
PROBE = r"""
.text
.globl main
.type main,@function
main:
  subq $40,%rsp
  movq %rsp,%rdi
  movl $39,%esi
  call seed
  cmpq %rsp,%rax
  jne .Lerr
  cmpq $41,16(%rsp)
  jne .Lerr
  xorl %eax,%eax
  jmp .Ldone
.Lerr:
  movl $1,%eax
.Ldone:
  addq $40,%rsp
  ret
.section .note.GNU-stack,"",@progbits
"""

@unittest.skipUnless(os.getenv("AIRCC"),"set AIRCC to the built candidate driver")
class MemoryInterop(unittest.TestCase):
    def test_memory(self):
        for ref in ("gcc","clang"):
            for opt in ("-O0","-O2"):
                for air_role in ("caller","callee"):
                    with self.subTest(ref=ref,opt=opt,air=air_role),tempfile.TemporaryDirectory() as d:
                        d=Path(d)
                        for role,src in (("caller",CALLER),("callee",CALLEE)):
                            (d/(role+".c")).write_text(src)
                            cc=os.environ["AIRCC"] if role==air_role else ref
                            sp.run([cc,"-std=c23",opt,"-c",role+".c","-o",role+".o"],cwd=d,check=True)
                        sp.run([ref,"caller.o","callee.o",*([os.environ["AIRCC_RUNTIME"]] if "AIRCC_RUNTIME" in os.environ else []),"-o","run"],cwd=d,check=True)
                        sp.run([d/"run"],check=True)
                        if air_role=="callee":
                            (d/"probe.s").write_text(PROBE)
                            sp.run([ref,"probe.s","callee.o",*([os.environ["AIRCC_RUNTIME"]] if "AIRCC_RUNTIME" in os.environ else []),"-o","probe"],cwd=d,check=True)
                            sp.run([d/"probe"],check=True)

if __name__ == "__main__":
    unittest.main()
