#!/usr/bin/env python3
"""Check all-ones literal rewriting in actual AIRcc native C objects."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
typedef unsigned long W;
W complement(W x, W y) { return (x + y) ^ 0xffffffffffffffffUL; }
W negate(W x,W y) { return 0xffffffffffffffffUL * (x+y); }
long signed_complement(long x,long y) { return (x+y) ^ -1L; }
long signed_negate(long x,long y) { return (x+y) * -1L; }
W partial_xor(W x) { return (x + 17) ^ 0xffffffffUL; }
W partial_mul(W x) { return (x + 17) * 0xffffffffUL; }
W narrow_xor(unsigned x) { return x ^ (unsigned)-1; }
W narrow_mul(unsigned x) { return x * (unsigned)-1; }
W shared(W x, W *out) { *out = x; return x * (W)-1; }
W volatile_xor(volatile W *p) { W x=*p; return (x ^ (W)-1) + *p; }
W volatile_mul(volatile W *p) { return *p * (W)-1; }
W guarded(W x, W y) { if (!y) return 7; return (x / y) * (W)-1; }
extern W producer(W);
W call_negate(W x) { return producer(x) * (W)-1; }
"""

DRIVER = r"""
typedef unsigned long W;
W complement(W,W), negate(W,W), partial_xor(W), partial_mul(W);
long signed_complement(long,long), signed_negate(long,long);
W narrow_xor(unsigned), narrow_mul(unsigned), shared(W,W*);
W volatile_xor(volatile W*), volatile_mul(volatile W*);
W guarded(W,W), call_negate(W);
W dirty_xor(W), dirty_mul(W);
__asm__(".text\n.globl dirty_xor\ndirty_xor: jmp narrow_xor\n.globl dirty_mul\ndirty_mul: jmp narrow_mul\n");
static unsigned calls;
W producer(W x) { ++calls; return x + 1; }
int main(void) {
    W x = 1;
    for (unsigned i=0; i!=16384; ++i) {
        if (i<32) x=((W)((i&16)!=0)<<63) | (i&15);
        else x=x*6364136223846793005UL+1442695040888963407UL;
        unsigned n=(unsigned)x;
        W copy=~x, y=(x>>19)&31;
        long s=(long)(n&0xffff)-0x8000;
        volatile W v=x;
        if (complement(x,y)!=~(x+y) || negate(x,y)!=0UL-(x+y) ||
            signed_complement(s,3)!=~(s+3) || signed_negate(s,3)!=-(s+3) ||
            partial_xor(x)!=((x+17)^0xffffffffUL) ||
            partial_mul(x)!=(x+17)*0xffffffffUL ||
            narrow_xor(n)!=(W)~n || narrow_mul(n)!=(W)(0u-n) ||
            dirty_xor(x)!=(W)~n || dirty_mul(x)!=(W)(0u-n) ||
            shared(x,&copy)!=0UL-x || copy!=x ||
            volatile_xor(&v)!=~0UL || volatile_mul(&v)!=0UL-x ||
            guarded(x,0)!=7 || guarded(x,y?y:1)!=0UL-x/(y?y:1) ||
            call_negate(x)!=0UL-(x+1) || calls!=i+1) return 1;
    }
    return 0;
}
"""


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix="air-c23-all-bits-unary-") as temp:
        d = Path(temp)
        (d / "rules.c").write_text(SOURCE)
        (d / "driver.c").write_text(DRIVER)
        sp.run([air, "-std=gnu23", "-O2", "-c", "rules.c", "-o", "rules.o"],
               cwd=d, check=True, timeout=90)
        sp.run([gcc, "-O2", "driver.c", "rules.o", "-o", "verify"], cwd=d,
               check=True, timeout=90)
        sp.run([d / "verify"], cwd=d, check=True, timeout=30)
        dis = sp.check_output(["objdump", "-d", "--no-show-raw-insn", "rules.o"],
                              cwd=d, text=True, timeout=30)

        def body(name):
            return dis.split(f"<{name}>:\n", 1)[1].split("\n\n", 1)[0]

        for name, unary, binary in (
            ("complement", "not", "xor"), ("negate", "neg", "imul"),
            ("signed_complement", "not", "xor"), ("signed_negate", "neg", "imul")
        ):
            code = body(name)
            if not re.search(rf"\b{unary}[lq]?\s", code) or re.search(rf"\b{binary}[lq]?\s", code):
                raise RuntimeError(f"{name}: retained binary form\n{code}")
        for name, opcode in (("partial_xor", "xor"), ("partial_mul", "imul")):
            if not re.search(rf"\b{opcode}[lq]?\s", body(name)):
                raise RuntimeError(f"{name}: lost the full-width partial-mask binary operation")
        for name, opcode, unary in (("narrow_xor","xor","not"),("narrow_mul","imul","neg")):
            code=body(name)
            # Narrow 32-bit arithmetic may use a native dword unary (which
            # implicitly zero-extends in hardware) or a full-width unary
            # followed by mandatory dword normalization. The dirty-ABI oracle
            # above independently checks that unspecified upper bits cannot escape.
            if re.search(rf"\b{unary}[l]?\s+%(?:e\w+|r\d+d)\b",code):
                pass
            elif re.search(rf"\b{unary}[lq]?\s+%r",code):
                if not re.search(rf"\b{unary}[lq]?\s+%r[^\n]*\n[^\n]*\bmov[l]?\s+%e\w+,%e\w+",code):
                    raise RuntimeError(f"{name}: lost normalization after wide unary\n{code}")
            elif not re.search(rf"\b{opcode}[lq]?\s",code):
                raise RuntimeError(f"{name}: no narrow binary or normalized unary\n{code}")
        # Verify explicit --no-air-lowbits-operands preserves dirty-ABI correctness
        # and emits either a native 32-bit unary or narrow binary form.
        sp.run([air,"-std=gnu23","-O2","--no-air-lowbits-operands","-c","rules.c","-o","off.o"],
               cwd=d,check=True,timeout=90)
        off_dis=sp.check_output(["objdump","-d","--no-show-raw-insn","off.o"],cwd=d,text=True,timeout=30)
        for name,opcode,unary in (("narrow_xor","xor","not"),("narrow_mul","imul","neg")):
            off_body=off_dis.split(f"<{name}>:\n",1)[1].split("\n\n",1)[0]
            if not re.search(rf"\b(?:{opcode}[lq]?|{unary}[l]?)\s",off_body):
                raise RuntimeError(f"{name}: explicit-off carrier guard regressed\n{off_body}")
        sp.run([gcc,"-O2","driver.c","off.o","-o","verify-off"],cwd=d,check=True,timeout=90)
        sp.run([d/"verify-off"],cwd=d,check=True,timeout=30)
        for name, count in (("volatile_xor", 2), ("volatile_mul", 1)):
            if len(re.findall(r"\bmov[q]?\s+\(%rdi\)", body(name))) != count:
                raise RuntimeError(f"{name}: wrong observable read count\n{body(name)}")
        if not re.search(r"\bdiv[q]?\s", body("guarded")):
            raise RuntimeError("guarded divide disappeared")
        if len(re.findall(r"\bcall[q]?\s", body("call_negate"))) != 1:
            raise RuntimeError("external operand evaluation must execute exactly one call")


if __name__ == "__main__":
    main(*sys.argv[1:])
