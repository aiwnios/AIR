"""Dropping unused x64 scalar return copies must keep calls and ABI effects."""
import ctypes
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

aircc, hostcc = (str(Path(arg).resolve()) for arg in sys.argv[1:])
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    Path("common.h").write_text("""
        typedef struct { unsigned long left, right; } Pair;
        typedef struct { unsigned long a, b, c; } Big;
        typedef int (*Callback)(unsigned);
        extern int int_result(unsigned);
        extern double double_result(unsigned);
        extern int wide_result(unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned);
        extern Pair pair_result(unsigned);
        extern Big big_result(unsigned);
        extern long double x87_result(unsigned);
        extern unsigned events;
    """)
    Path("oracle.c").write_text("""
        #include "common.h"
        unsigned events;
        int int_result(unsigned x) { events += x; return x * 3; }
        double double_result(unsigned x) { events += x; return x + .5; }
        int wide_result(unsigned a, unsigned b, unsigned c, unsigned d,
                        unsigned e, unsigned f, unsigned g) {
            events += a + b + c + d + e + f + g;
            return 29;
        }
        Pair pair_result(unsigned x) { events += x; return (Pair){x,x+5}; }
        Big big_result(unsigned x) { events += x; return (Big){x,x+5,x+6}; }
        long double x87_result(unsigned x) { events += x; return x + 1.25L; }
    """)
    Path("user.c").write_text("""
        #include "common.h"
        unsigned drop_int(unsigned x) { int_result(x); return 37; }
        unsigned drop_fp(unsigned x) { double_result(x); return 11; }
        unsigned drop_wide(unsigned x) { wide_result(x,2,3,4,5,6,7); return 7; }
        unsigned drop_indirect(Callback fn, unsigned x) { fn(x); return 13; }
        unsigned keep(unsigned x) {
            Pair p = pair_result(x);
            Big b = big_result(x+1);
            return p.left + p.right + b.a + b.b + b.c +
                   int_result(x+2) + (unsigned)(double_result(x+3)*2.0);
        }
        unsigned keep_x87_clean(unsigned x) {
            for (unsigned i=0;i<32;i++) x87_result(x);
            return (unsigned)(x87_result(x) * 4.0L);
        }
    """)
    for opt in ("-O0", "-O2"):
        subprocess.run([aircc,opt,"-fPIC","-c","user.c","-o","user.o"],check=True)
        so=Path(f"lib{opt[2:]}.so").resolve()
        subprocess.run([hostcc,"-shared","-fPIC","oracle.c","user.o","-o",so],check=True)
        lib=ctypes.CDLL(str(so))
        events=ctypes.c_uint.in_dll(lib,"events")
        for arg in (1,9,38):
            events.value=0
            assert lib.drop_int(arg)==37 and events.value==arg
            assert lib.drop_fp(arg)==11 and events.value==2*arg
            assert lib.drop_wide(arg)==7 and events.value==3*arg+27
            assert lib.drop_indirect(lib.int_result,arg)==13 and events.value==4*arg+27
            assert lib.keep(arg)==10*arg+32 and events.value==8*arg+33
            assert lib.keep_x87_clean(arg)==4*arg+5 and events.value==41*arg+33
        if opt == "-O2":
            dis=subprocess.check_output(["objdump","-d","--no-show-raw-insn","user.o"],text=True)
            for name in ("drop_int","drop_fp","drop_wide","drop_indirect"):
                body=dis.split(f"<{name}>:",1)[1].split("\n\n",1)[0]
                assert len(re.findall(r"\bcall\w*\s",body))==1, (name,body)
                assert not re.search(r"\bcall.*\n.*\bmov\w*\s+%(?:rax|xmm0),",body), (name,body)
