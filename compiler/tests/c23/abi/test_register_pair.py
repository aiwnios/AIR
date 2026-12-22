"""Both classes, both orders, and homogeneous register pairs across ELF TUs."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CASES=[
    ("int","double","-7","9.5","3","2.25","-4","7.25"),
    ("double","unsigned char","1.75","5","0.25","6","2.0","255"),
    ("long","long","-10000000000L","7","123","17","-9999999877L","-10"),
    ("double","double","9.25","2.125","1.5","1.125","10.75","1.0"),
]

@unittest.skipUnless(os.getenv("AIRCC"),"set AIRCC to the built candidate driver")
class RegisterPair(unittest.TestCase):
    def test_pair(self):
        for tag,(a,b,aa,bb,ap,bp,ax,bx) in enumerate(CASES):
            head=f"typedef struct {{ {a} a; {b} b; }} P; P go(P p);"
            callee=head+f"P go(P p){{ p.a+={ap}; p.b-={bp}; return p; }}"
            caller=head+f"static P (*volatile f)(P)=go; int main(void){{ P p=f((P){{{aa},{bb}}}); return p.a!={ax} || p.b!={bx}; }}"
            for ref in ("gcc","clang"):
                for opt in ("-O0","-O2"):
                    for airrole in ("caller","callee"):
                        with self.subTest(case=tag,ref=ref,opt=opt,air=airrole),tempfile.TemporaryDirectory() as d:
                            d=Path(d)
                            for role,src in (("caller",caller),("callee",callee)):
                                (d/(role+".c")).write_text(src)
                                cc=os.environ["AIRCC"] if role==airrole else ref
                                sp.run([cc,"-std=c23",opt,"-c",role+".c","-o",role+".o"],cwd=d,check=True)
                            sp.run([ref,"caller.o","callee.o",*([os.environ["AIRCC_RUNTIME"]] if "AIRCC_RUNTIME" in os.environ else []),"-o","run"],cwd=d,check=True)
                            sp.run([d/"run"],check=True)
if __name__ == "__main__":
    unittest.main()
