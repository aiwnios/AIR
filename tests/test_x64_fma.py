"""Check AIRcc x64 FMA3 encodings, target opt-in and IEEE behavior."""
import re
import shutil
import subprocess as sp
import tempfile
from pathlib import Path

from test_risc_fma import AIRCC, ORACLE, run


def code(w, ty, builtin):
    rows = []
    for kind, body in (
        ("direct", f"return {builtin}(a,b,c);"),
        ("neg", f"return {builtin}(a,b,-c);"),
        ("ordinary", "return a*b+c;"),
        ("ordinary_neg", "return a*b+(-c);"),
        ("unused", f"(void){builtin}(a,b,c); return c;"),
        ("equal", f"return {builtin}(a,a,a);"),
        ("alias_bc", f"return {builtin}(a,b,b);"),
        ("literal_add", f"return {builtin}(a,b,0x1.2p0);"),
    ):
        rows.append(f"{ty} {kind}{w}({ty} a,{ty} b,{ty} c){{{body}}}")
    rows.append(f"void pressure{w}(const volatile {ty} *p,{ty} *out){{")
    rows.extend(f"  {ty} v{i}=p[{i}];" for i in range(32))
    # Keep every load live until the first FMA. Permute every operand role
    # across actual GP/SIMD allocation pressure, and consume all loaded values.
    rows.extend(f"  out[{i}]={builtin}(v{i},v{(i+11)%32},v{(i+21)%32});"
                for i in range(32))
    nested = "p[32]"
    for i in reversed(range(16)):
        nested = f"{builtin}(p[{i}],p[{i+16}],{nested})"
    rows.append(f"  out[32]={nested};")
    rows.append("}")
    return "\n".join(rows)


def extend_oracle(w, ty, lib, zero):
    decl = "\n".join(f"extern {ty} {kind}{w}({ty},{ty},{ty});"
                     for kind in ("equal", "alias_bc", "literal_add"))
    # Volatile input prevents constant folding or accidental external
    # computation of values before setting the selected rounding mode.
    return decl+f"""
extern void pressure{w}(const volatile {ty} *,{ty} *);
static int check{w}(void) {{
  volatile {ty} x[33]; {ty} out[33], ref[33];
  for (int j=0;j<33;j++) x[j]=(j-14)*({ty})0x1.23456789abcdefp-8;
  x[0]={zero}; x[7]=({ty})0x1p-22;
  feclearexcept(FE_ALL_EXCEPT);
  for (int j=0;j<32;j++) ref[j]={lib}(x[j],x[(j+11)%32],x[(j+21)%32]);
  ref[32]=x[32];
  for (int j=15;j>=0;j--) ref[32]={lib}(x[j],x[j+16],ref[32]);
  int flags=fetestexcept(FE_ALL_EXCEPT);
  feclearexcept(FE_ALL_EXCEPT);
  pressure{w}(x,out);
  if (fetestexcept(FE_ALL_EXCEPT)!=flags) return 7;
  for (int j=0;j<33;j++) if (!same{w}(ref[j],out[j])) return 8;
  if (!same{w}(equal{w}(x[5],x[6],x[7]), {lib}(x[5],x[5],x[5])) ||
      !same{w}(alias_bc{w}(x[5],x[6],x[7]), {lib}(x[5],x[6],x[6])) ||
      !same{w}(literal_add{w}(x[5],x[6],x[7]), {lib}(x[5],x[6],0x1.2p0))) return 9;
  return 0;
}}
"""


def main():
    cc, objdump = shutil.which("gcc"), shutil.which("objdump")
    if not cc or not objdump:
        return 77
    with tempfile.TemporaryDirectory(prefix="air-x64-fma-") as tmp:
        work = Path(tmp)
        src, oracle, obj, exe = (work/x for x in ("explicit.c", "oracle.c", "explicit.o", "test"))
        src.write_text(code(32,"float","__builtin_fmaf")+"\n"+code(64,"double","__builtin_fma"))
        additions = extend_oracle(32,"float","fmaf","-0.0f")+extend_oracle(64,"double","fma","-0.0")
        oracle.write_text(ORACLE.replace("int main(void) {",
                          additions+"""
int main(void) {
#ifndef AIR_FMA_BASELINE
  if (!__builtin_cpu_supports("fma") || !__builtin_cpu_supports("avx")) return 77;
#endif
""").replace("if (fesetround(rounds[r])) return 2;",
             """if (fesetround(rounds[r])) return 2;
    int err;
    if ((err=check32()) || (err=check64())) return err;"""))
        modes = [
            (["-fno-math-errno", "-mfma"], True),
            (["-fno-math-errno", "-mfma", "-mno-fma"], False),
            (["-fno-math-errno", "-D__FMA__=1"], False),
            (["-mfma"], False),
            (["-fno-math-errno"], False),
        ]
        for opt in ("-O0", "-O2"):
            for extra, enabled in modes:
                run(AIRCC, "-ffreestanding", opt, *extra, "-c", src, "-o", obj)
                dump = run(objdump, "-Dr", "--section=.text", obj)
                labels = list(re.finditer(r"(?m)^[0-9a-f]+ <([a-z0-9_]+)>:$", dump))
                symbols = {label[1]: dump[label.end():labels[i+1].start() if i+1<len(labels)
                                          else len(dump)] for i,label in enumerate(labels)}
                for w, suffix in ((32, "ss"), (64, "sd")):
                    for kind in ("direct", "neg", "ordinary", "ordinary_neg", "unused",
                                 "equal", "alias_bc", "literal_add", "pressure"):
                        body = symbols[f"{kind}{w}"]
                        is_explicit = not kind.startswith("ordinary")
                        fused = re.findall(rf"\bvfmadd213{suffix}\s+([^\n]+)",body)
                        assert len(fused) == ((48 if kind=="pressure" else 1)
                                              if enabled and is_explicit else 0), body
                        assert bool(re.search(r"\bR_X86_64_\w+\s+fmaf?[-+]",body)) == (
                            is_explicit and not enabled), body
                        if kind=="pressure" and enabled and opt=="-O2":
                            assert any("(%rbp)" in form for form in fused), (
                                f"{opt} pressure fixture failed to induce addend spill", fused[:4])
                run(cc, "-O2", "-frounding-math", "-ffp-contract=off", "-fno-builtin",
                    *([] if enabled else ["-DAIR_FMA_BASELINE"]),
                    oracle, obj, "-lm", "-o", exe)
                status = sp.run([exe], timeout=30).returncode
                if status != 0:
                    if enabled and status == 77:
                        return 77
                    raise AssertionError((opt, extra, status))
        print("x64: explicit FMA3 vs libm, all rounding modes, flags, aliases, literals, spills and feature controls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
