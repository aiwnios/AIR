"""Check exact x64 scalar RHS folding through AIRcc and a separate SysV caller."""
import os
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
cc, host = sys.argv[1:]
enable = "--air-x64-scalar-fp-mem"
disable = "--no-air-x64-scalar-fp-mem"
source = r"""
void guard(float *d, const float *x, volatile float *y) { *d = *x / *y; }
void duplicate(float *d, const float *x) { float z = *x; *d = z*z; }
void retain(double *d, const double *x, const double *y) {
    double z = *x;
    d[0] = z - *y;
    d[1] = z;
}
extern float helper(float);
void across(float *d, const float *x, float y) {
    float t = helper(*x);
    d[0] = t+y;
    d[1] = t-y;
}
"""
for kind, suffix in (("float", "s"), ("double", "d")):
    source += f"""
void ops_{suffix}({kind} *d, const {kind} *x, const {kind} *y, long i) {{
    d[0] = x[0]+y[1];
    d[1] = x[1]-y[i];
    d[2] = x[2]*y[3];
    d[3] = x[3]/y[0];
}}
void cmp_{suffix}(int *d, const {kind} *x, const {kind} *y) {{
    d[0] = x[0] < y[0]; d[1] = x[1] <= y[1];
    d[2] = x[2] > y[2]; d[3] = x[3] >= y[3];
    d[4] = *x == *y; d[5] = *x != *y;
    d[6] = *x > ({kind})0.625; d[7] = *y < ({kind})1.125;
}}
void literal_{suffix}({kind} *d, const {kind} *x) {{
    d[0] = x[0]+({kind})0.625;
    d[1] = x[1]-({kind})1.125;
    d[2] = x[2]*({kind})0.625;
    d[3] = x[3]/({kind})1.125;
}}
"""
# Keep more independent scalar sources live across stores than fit in XMMs.
source += "void pressure(double *d, const double *x) {\n"
for i in range(20):
    source += f"  double v{i} = x[{i}];\n"
for i in range(20):
    source += f"  d[{i}] = x[20] - v{i};\n"
source += "}\n"
source += "void cmp_pressure(int *d, const double *x) {\n"
for i in range(20):
    source += f"  double v{i} = x[{i}];\n"
for i in range(20):
    source += f"  d[{i}] = x[20] > v{i};\n"
source += "}\n"
harness = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xmmintrin.h>
extern void ops_s(float *, const float *, const float *, long);
extern void ops_d(double *, const double *, const double *, long);
extern void pressure(double *, const double *);
extern void cmp_pressure(int *, const double *);
extern void cmp_s(int *, const float *, const float *);
extern void cmp_d(int *, const double *, const double *);
extern void literal_s(float *, const float *);
extern void literal_d(double *, const double *);
extern void retain(double *, const double *, const double *);
extern void across(float *, const float *, float);
float helper(float x) { return x; }
static const uint32_t f[] = {0,0x80000000,1,0x80000001,0x3f800000,0x40400000,
    0x7f7fffff,0x7f800000,0xff800000,0x7fc00123,0xffc00345,0x7f800123};
static const uint64_t g[] = {0,0x8000000000000000,1,0x8000000000000001,
    0x3ff0000000000000,0x4008000000000000,0x7fefffffffffffff,0x7ff0000000000000,
    0xfff0000000000000,0x7ff8000000000123,0xfff8000000000345,0x7ff0000000000123};
static void result(const void *p, size_t n) {
    unsigned flags = _mm_getcsr() & 63;
    fwrite(p, 1, n, stdout);
    putchar(flags);
}
int main(void) {
    unsigned saved = _mm_getcsr();
    for (unsigned mode=0; mode<4; ++mode)
    for (int i=0; i<12; ++i) for (int j=0; j<12; ++j) {
        float a[4], b[4], c[4];
        double u[21], v[4], w[20];
        unsigned mx = 0x1f80 | (mode << 13);
        for (int k=0; k<4; ++k) {
            memcpy(a+k, f+i, 4); memcpy(b+k, f+j, 4);
            memcpy(u+k, g+i, 8); memcpy(v+k, g+j, 8);
        }
        _mm_setcsr(mx); ops_s(c,a,b,2); result(c,sizeof c);
        _mm_setcsr(mx); ops_d(w,u,v,2); result(w,4*sizeof *w);
        int comparisons[8];
        _mm_setcsr(mx); cmp_s(comparisons,a,b); result(comparisons,sizeof comparisons);
        _mm_setcsr(mx); cmp_d(comparisons,u,v); result(comparisons,sizeof comparisons);
        _mm_setcsr(mx); literal_s(c,a); result(c,sizeof c);
        _mm_setcsr(mx); literal_d(w,u); result(w,4*sizeof *w);
        _mm_setcsr(mx); retain(w,u,v); result(w,2*sizeof *w);
        _mm_setcsr(mx); across(c,a,b[0]); result(c,2*sizeof *c);
        for (int k=0; k<21; ++k) memcpy(u+k, g+(j+k)%12, 8);
        _mm_setcsr(mx); pressure(w,u); result(w,sizeof w);
        int pressure_comparison[20];
        _mm_setcsr(mx); cmp_pressure(pressure_comparison,u); result(pressure_comparison,sizeof pressure_comparison);
    }
    _mm_setcsr(saved);
    return ferror(stdout);
}
"""

with tempfile.TemporaryDirectory() as td:
    path = Path(td)
    c, h, obj, exe = (path / x for x in ("test.c", "host.c", "test.o", "app"))
    c.write_text(source)
    h.write_text(harness)
    env = dict(os.environ, AIR_ALLOC_VERIFY="1")

    def build(*flags):
        sp.run([cc, "-O3", *flags, "-c", c, "-o", obj], check=True, env=env)
        return obj.read_bytes()

    def run():
        sp.run([host, "-no-pie", h, obj, "-o", exe], check=True)
        return sp.check_output([exe])

    def asm(name):
        return sp.check_output(["objdump", "-d", "--no-show-raw-insn",
                                "--disassemble="+name, obj], text=True)

    for flag in ("-O0", "-O1", "-O2", "-g", "-fasynchronous-unwind-tables",
                 "-mabi=sysv", "--no-air-global-regalloc"):
        assert build(flag, enable) == build(flag, disable), flag
    # The MS ABI adapter accepts integer/pointer parameters and results.
    c.write_text("int ms(double *d, const double *x, const double *y) { *d = *x - *y; return 0; }")
    assert build("-mabi=ms", enable) == build("-mabi=ms", disable)
    c.write_text(source)
    assert build() == build(enable, disable)
    assert build("-O3-aggressive") == build("-O3-aggressive", enable)
    assert build("-O3-aggressive", disable) != build("-O3-aggressive")
    for arch in ("-march=x86-64", "-mavx"):
        execute = arch != "-mavx" or " avx " in Path("/proc/cpuinfo").read_text()
        control = build(arch, disable)
        expected = run() if execute else None
        assert build(arch, disable, enable) != control
        prefix = "v" if arch == "-mavx" else ""
        for suffix in ("s", "d"):
            code = asm("ops_"+suffix)
            for op in ("add", "sub", "mul", "div"):
                assert re.search(r"\b"+prefix+op+"s"+suffix+r"\s+.*\(", code), code
        for name in ("guard", "duplicate"):
            assert not re.search(r"(?:div|mul)ss\s+.*\(", asm(name)), name
        assert re.search(r"subsd\s+.*\(%rbp\)", asm("pressure")), asm("pressure")
        if prefix:
            # The live left input and destination use separate VEX fields.
            assert "vmovapd" not in asm("retain"), asm("retain")
        if execute:
            assert run() == expected, arch
