"""Execute explicit scalar AIR FMA and compare it with cross libc libm."""
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

AIR = Path(sys.argv[1]).resolve()
AIRCC = Path(sys.argv[2]).resolve() if len(sys.argv)>2 else None

ORACLE = r"""
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern float direct32(float, float, float), neg32(float, float, float);
extern float ordinary32(float, float, float), unused32(float, float, float);
extern double direct64(double, double, double), neg64(double, double, double);
extern double ordinary64(double, double, double), unused64(double, double, double);

static int same32(float x, float y) {
  uint32_t a,b; memcpy(&a,&x,4); memcpy(&b,&y,4);
  return a==b || (isnan(x)&&isnan(y));
}
static int same64(double x, double y) {
  uint64_t a,b; memcpy(&a,&x,8); memcpy(&b,&y,8);
  return a==b || (isnan(x)&&isnan(y));
}

#define TRY(T, WIDTH, FUN, X, Y, Z, NEG) do { \
  feclearexcept(FE_ALL_EXCEPT); \
  T ref = FUN(X,Y,NEG ? -(Z) : (Z)); \
  int expected_flags = fetestexcept(FE_ALL_EXCEPT); \
  feclearexcept(FE_ALL_EXCEPT); \
  T got = NEG ? neg##WIDTH(X,Y,Z) : direct##WIDTH(X,Y,Z); \
  int actual_flags = fetestexcept(FE_ALL_EXCEPT); \
  if (!same##WIDTH(got,ref) || actual_flags!=expected_flags) { \
    fprintf(stderr,"width=%d neg=%d input=%a,%a,%a got=%a ref=%a flags=%x/%x\n", \
            WIDTH,NEG,(double)(X),(double)(Y),(double)(Z),(double)got,(double)ref, \
            actual_flags,expected_flags); \
    return 1; \
  } \
} while(0)

int main(void) {
  int rounds[] = { FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO };
  const float v32[][3] = {
    {1+0x1p-13f,1-0x1p-13f,-1}, {1+0x1p-13f,1-0x1p-13f,1},
    {1,1,0x1p-24f}, {0,2,-0.0f}, {-0.0f,1,-0.0f}, {1,1,-1},
    {INFINITY,0,1}, {INFINITY,1,-INFINITY}, {NAN,1,2},
    {0x1p-126f,0x1p-24f,0}, {0x1.fffffep+127f,2,0},
    {0x1.23456p+1f,-0x1.fffffep-2f,0x1.abcdp+1f}
  };
  const double v64[][3] = {
    {1+0x1p-27,1-0x1p-27,-1}, {1+0x1p-27,1-0x1p-27,1},
    {1,1,0x1p-53}, {0,2,-0.0}, {-0.0,1,-0.0}, {1,1,-1},
    {INFINITY,0,1}, {INFINITY,1,-INFINITY}, {NAN,1,2},
    {0x1p-1022,0x1p-53,0}, {0x1.fffffffffffffp+1023,2,0},
    {0x1.23456p+1,-0x1.fffffffffffffp-2,0x1.abcdp+1}
  };
  for (unsigned r=0;r<4;r++) {
    if (fesetround(rounds[r])) return 2;
    for (unsigned i=0;i<sizeof(v32)/sizeof(v32[0]);i++)
      for (int n=0;n<2;n++) {
        TRY(float,32,fmaf,v32[i][0],v32[i][1],v32[i][2],n);
        TRY(double,64,fma,v64[i][0],v64[i][1],v64[i][2],n);
      }
    /* A discarded result still observes invalid in the floating environment. */
    feclearexcept(FE_ALL_EXCEPT); (void)unused32(INFINITY,0,1);
    if (!fetestexcept(FE_INVALID)) return 3;
    feclearexcept(FE_ALL_EXCEPT); (void)unused64(INFINITY,0,1);
    if (!fetestexcept(FE_INVALID)) return 4;
  }
  if (fesetround(FE_TONEAREST)) return 5;
  if (!same32(ordinary32(1+0x1p-13f,1-0x1p-13f,-1),0) ||
      !same64(ordinary64(1+0x1p-27,1-0x1p-27,-1),0)) return 6;
  return 0;
}
"""


def source(w, kind):
    ty = f"f{w}"
    name = f"{kind}{w}"
    rows = [f"fn {name} {ty} {ty} {ty} {ty}", "block 0"]
    rows += [f"{i} = arg {ty} 0 0 0 0 {i}" for i in range(3)]
    if kind == "neg":
        rows += [f"3 = fneg {ty} 2 0 0 0 0", f"4 = fma {ty} 0 1 3 0 0", "ret 4"]
    elif kind == "ordinary":
        rows += [f"3 = fmul {ty} 0 1 0 0 0", f"4 = fadd {ty} 3 2 0 0 0", "ret 4"]
    else:
        rows += [f"3 = fma {ty} 0 1 2 0 0", "ret 3" if kind == "direct" else "ret 2"]
    return "\n".join(rows) + "\n"


def run(*cmd):
    return sp.run(cmd, check=True, stdout=sp.PIPE, text=True, timeout=30).stdout


def check_c23(work, triple, cc, qemu, oracle, exe):
    objdump = shutil.which(f"{triple}-linux-gnu-objdump")
    assert objdump, f"missing objdump for {triple}"
    csrc, obj = work/"explicit.c", work/"explicit.o"
    forms = []
    for w, ty, builtin in ((32, "float", "__builtin_fmaf"), (64, "double", "__builtin_fma")):
        signature = f"{ty} {{}}{w}({ty} a,{ty} b,{ty} c)"
        for kind, body in (
            ("direct", f"return {builtin}(a,b,c);"),
            ("neg", f"return {builtin}(a,b,-c);"),
            ("ordinary", "return a*b+c;"),
            ("ordinary_neg", "return a*b+(-c);"),
            ("unused", f"(void){builtin}(a,b,c); return c;"),
        ):
            forms.append(signature.format(kind)+"{"+body+"}")
    csrc.write_text("\n".join(forms)+"\n")
    for flags in ([], ["-fno-math-errno"], ["-fno-math-errno", "-fmath-errno"]):
        run(AIRCC, f"--target={triple}-linux-gnu", "-ffreestanding", "-O2",
            *flags, "-c", csrc, "-o", obj)
        dump = run(objdump, "-Dr", "--section=.text", obj)
        labels = list(re.finditer(r"(?m)^[0-9a-f]+ <([a-z0-9_]+)>:$", dump))
        symbols = {label[1]: dump[label.end():labels[i+1].start() if i+1<len(labels)
                                   else len(dump)] for i,label in enumerate(labels)}
        enabled = flags == ["-fno-math-errno"]
        for w in (32, 64):
            for kind in ("direct", "neg", "ordinary", "ordinary_neg", "unused"):
                body = symbols[f"{kind}{w}"]
                explicit = kind in ("direct", "neg", "unused")
                assert len(re.findall(r"\bfmadd(?:\.[sd])?\s",body)) == (explicit and enabled), body
                assert bool(re.search(r"\bR_\w+\s+fmaf?\b",body)) == (explicit and not enabled), body
                if kind.startswith("ordinary"):
                    assert re.search(r"\bfmul(?:\.[sd])?\s",body), body
        run(cc, "-O2", "-frounding-math", "-ffp-contract=off", "-fno-builtin",
            "-Wl,-z,noexecstack", "-static", obj, oracle, "-lm", "-o", exe)
        run(qemu, exe)
    print(f"{triple}: AIRcc explicit builtin FMADD, negated third, errno fallback and no contraction")


def main():
    count = 0
    with tempfile.TemporaryDirectory(prefix="air-fma-") as tmp:
        work = Path(tmp)
        form = work / "fn.air"
        invalid = work / "invalid.air"
        invalid.write_text(source(32, "direct").replace("2 = arg f32", "2 = arg f64"))
        assert sp.run([AIR, "check", invalid], capture_output=True).returncode
        form.write_text(source(32, "direct"))
        assert sp.run([AIR, "emit", "x64-sysv", form, work/"x.bin"],
                      capture_output=True).returncode
        assert not (work/"x.bin").exists()

        for target, triple in (("aarch64", "aarch64"), ("rv64", "riscv64")):
            cc = shutil.which(f"{triple}-linux-gnu-gcc")
            qemu = shutil.which(f"qemu-{triple}")
            if not cc or not qemu:
                continue
            libm = run(cc, "-print-file-name=libm.a").strip()
            if not Path(libm).is_file():
                continue
            lines = [".text"]
            for w in (32, 64):
                for kind in ("direct", "neg", "ordinary", "unused"):
                    name = f"{kind}{w}"
                    form.write_text(source(w, kind))
                    out = work/"out.bin"
                    run(AIR, "emit", target, form, out)
                    code = out.read_bytes()
                    out.unlink()
                    assert len(code)%4 == 0
                    words = [int.from_bytes(code[i:i+4], "little")
                             for i in range(0,len(code),4)]
                    # Confirm actual FMADD with width and dynamic rounding,
                    # not a call or an unfused multiply/add approximation.
                    if target == "aarch64":
                        fma = [((x & 0xffe08000) == (0x1f000000 if w==32 else 0x1f400000))
                               for x in words]
                    else:
                        fma = [((x & 0x0600707f) == (0x7043 | ((w==64)<<25)))
                               for x in words]
                    assert sum(fma) == (kind!="ordinary"), (name, target, words)
                    lines += [".p2align 2", f".globl {name}", f"{name}:"]
                    lines += [f".word {x}" for x in words]
            asm, oracle, exe = work/"code.S", work/"oracle.c", work/"check"
            asm.write_text("\n".join(lines)+"\n")
            oracle.write_text(ORACLE)
            run(cc, "-O2", "-frounding-math", "-ffp-contract=off", "-fno-builtin",
                "-Wl,-z,noexecstack", "-static", asm, oracle, "-lm", "-o", exe)
            run(qemu, exe)
            print(f"{target}: F32/F64 FMADD vs libm in four rounding modes, flags and inactive contraction")
            if AIRCC is not None:
                check_c23(work, triple, cc, qemu, oracle, exe)
            count += 1
    return 0 if count else 77


if __name__ == "__main__":
    sys.exit(main())
