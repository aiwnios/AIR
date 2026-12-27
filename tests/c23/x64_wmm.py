#!/usr/bin/env python3
"""Compare all legacy 128-bit AES/PCLMUL controls across native SysV compilers."""
from pathlib import Path
import os
import re
import shutil
import subprocess as sp
import sys
import tempfile

air, ref = map(os.path.abspath, sys.argv[1:3])
flags = ["-maes", "-mpclmul", "-mno-avx"]
simple = ["_mm_aesenc_si128(a,b)", "_mm_aesenclast_si128(a,b)",
          "_mm_aesdec_si128(a,b)", "_mm_aesdeclast_si128(a,b)",
          "_mm_aesimc_si128(a)"]
sig = "__m128i %s(int op,__m128i a,int i,__m128i b)"
decl = "#include <wmmintrin.h>\n"


def kernels(name):
    parts = [decl]
    for group in range(16):
        for op, expr in enumerate(("_mm_aeskeygenassist_si128(a,%d)",
                                   "_mm_clmulepi64_si128(a,b,%d)")):
            parts.extend([sig % ("static __attribute__((noinline)) k%d_%d" % (op, group)),
                          "{switch(i) {"])
            parts.extend("case %d: return %s;" % (i, expr % i)
                         for i in range(group * 16, group * 16 + 16))
            parts.append("default: return b;} }")
    parts.extend([sig % name, "{switch(op){"])
    parts.extend("case %d: return %s;" % pair for pair in enumerate(simple))
    for op in range(2):
        parts.append("case %d: switch(i>>4){" % (op + 5))
        parts.extend("case %d: return k%d_%d(op,a,i,b);" % (g, op, g) for g in range(16))
        parts.append("} break;")
    parts.append("} return b;}")
    return "\n".join(parts)


# Cross each compiler's XMM vector argument/return ABI, with scalar arguments
# interleaved. Avoid comparing checksums: a mismatch identifies exact controls.
runner = decl + sig % "test_kernel" + ";\n" + sig % "ref_kernel" + ";\n" + r"""
#include <stdio.h>
typedef union { __m128i v; unsigned long long q[2]; } Block;
static unsigned long long sample(unsigned long long *s){
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s;
}
int main(void){
    unsigned long long state=0x9ceb11947647bd35ull;
    for(int k=0;k<32;k++){
        Block a,b,x,y;
        for(int lane=0;lane<2;lane++){
            a.q[lane]=k==0?0:k==1?~0ull:sample(&state);
            b.q[lane]=k==2?a.q[lane]:sample(&state);
        }
        for(int op=0;op<7;op++)for(int i=0;i<(op<5?1:256);i++){
            x.v=test_kernel(op,a.v,i,b.v); y.v=ref_kernel(op,a.v,i,b.v);
            if(x.q[0]!=y.q[0]||x.q[1]!=y.q[1]){
                fprintf(stderr,"mismatch sample=%d op=%d imm=%02x\n",k,op,i);
                return 1;
            }
        }
    }
    return 0;
}
"""


def run(argv, reject=None):
    p = sp.run(argv, stdout=sp.PIPE, stderr=sp.PIPE, text=True)
    if reject is not None:
        if p.returncode and reject in p.stderr:
            return p.stderr
    elif p.returncode == 0:
        return p.stdout
    raise RuntimeError(f"{argv}: exit {p.returncode}\n{p.stderr[-3000:]}")


def check_objects(object_file):
    text = run(["objdump", "-dw", object_file])
    controls = {"44": set(), "df": set()}
    rounds = set()
    for line in text.splitlines():
        # Require legacy map/opcodes, not an external call, scalar emulation,
        # or a VEX/EVEX encoding that raises the host requirements.
        m = re.search(r":\s+66 (?:4[0-9a-f] )?0f (38|3a) ([0-9a-f]{2}) "
                      r"[0-9a-f]{2}(?: ([0-9a-f]{2}))?\s+([a-z]+)", line)
        if m and m[1] == "38":
            rounds.add(m[2])
        elif m and m[2] in controls and m[3]:
            controls[m[2]].add(int(m[3], 16))
    assert {"db","dc","dd","de","df"}.issubset(rounds), rounds
    assert all(v == set(range(256)) for v in controls.values()), controls


with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    src = Path("probe.c")
    for args, aes, pcl in [([], 0, 0), (["-maes"], 1, 0), (["-mpclmul"], 0, 1),
                           (["-maes", "-mno-aes", "-mpclmul"], 0, 1),
                           (["-march=x86-64-v3"], 0, 0), (["-march=haswell"], 0, 1),
                           (["-mno-pclmul", "-march=haswell"], 0, 0)]:
        src.write_text(f"#if (defined(__AES__) != {aes}) || (defined(__PCLMUL__) != {pcl})\n"
                       "#error wrong target macros\n#endif\n"
                       f"#if __has_builtin(__builtin_ia32_aesenc128) != {aes} || "
                       f"__has_builtin(__builtin_ia32_pclmulqdq128) != {pcl}\n"
                       "#error wrong builtin probe\n#endif\nint ok;\n")
        run([air, *args, "-c", src, "-o", "probe.o"])
    for args, expr, diagnostic in [
        ([], simple[0], "aes target option"), (["-D__AES__=1"], simple[0], "aes target option"),
        (["-maes"], "_mm_clmulepi64_si128(a,b,1)", "pclmul target option"),
        (flags, "_mm_clmulepi64_si128(a,b,i)", "constant immediate"),
        (flags, "_mm_clmulepi64_si128(a,b,256)", "in [0,255]"),
        (flags, "_mm_aeskeygenassist_si128(a,-1)", "in [0,255]"),
        (flags, "_mm_aeskeygenassist_si128(a,1.0)", "constant immediate"),
        (flags, "__builtin_ia32_aesenc128(a,1)", "vector of two")]:
        src.write_text(decl + sig % "tryit" + "{return " + expr + ";}\n")
        run([air, *args, "-c", src, "-o", "bad.o"], reject=diagnostic)
    Path("kern.c").write_text(kernels("test_kernel"))
    Path("ref.c").write_text(kernels("ref_kernel"))
    Path("runner.c").write_text(runner)
    Path("cpu.c").write_text('int main(void){__builtin_cpu_init();'
                             'return !(__builtin_cpu_supports("aes") && '
                             '__builtin_cpu_supports("pclmul"));}\n')
    run([ref, "cpu.c", "-o", "cpu"])
    host_ok = sp.run(["./cpu"]).returncode == 0
    for level in ("-O0", "-O2"):
        run([air, level, *flags, "-c", "kern.c", "-o", "test.o"])
        check_objects("test.o")
        if not host_ok:
            continue
        run([ref, level, *flags, "-c", "ref.c", "-o", "ref.o"])
        for driver in (ref, air):
            run([driver, level, "-c", "runner.c", "-o", "run.o"])
            run([ref, "test.o", "ref.o", "run.o", "-o", "compare"])
            run(["./compare"])
    print("Validated seven legacy opcode encodings and both sets of 256 immediate bytes at O0/O2.")
    print("Executed 16,544 exact 128-bit comparisons per compiler/ABI/tier."
          if host_ok else "CPU lacks AES or PCLMUL: execution not tested.")
