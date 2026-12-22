"""Contraction opt-in in native AIRcc, and cases that must not contract."""
import re
import shutil
import subprocess as sp
import tempfile
from pathlib import Path

from test_risc_fma import AIRCC, ORACLE, run


def code(w, ty):
    rows = []
    for kind, body in (
        ("direct", "return a*b+c;"),
        ("neg", "return a*b+(-c);"),
        ("sub", "return a*b-c;"),
        ("ordinary", f"volatile {ty} p=a*b; return p+c;"),
        ("unused", "(void)(a*b+c); return c;"),
        ("separate", f"{ty} p=a*b; return p+c;"),
        ("volatile", f"volatile {ty} q=c; return a*b+q;"),
        ("call", f"return a*b+opaque{w}(c);"),
        ("reversed", "return c-a*b;"),
        ("cast", f"return ({ty})(a*b)+c;"),
    ):
        rows.append(f"{ty} {kind}{w}({ty} a,{ty} b,{ty} c){{{body}}}")
    return f"extern {ty} opaque{w}({ty});\n"+"\n".join(rows)


def run_target(work, arch, cc, objdump, vm):
    source, obj, oracle, exe = (work/x for x in ("expr.c","expr.o","oracle.c","test"))
    source.write_text(code(32,"float")+"\n"+code(64,"double")+"\n")
    controls = []
    for opt in ([], ["-ffp-contract=off"], ["-ffp-contract=on"],
                ["-ffp-contract=on","-ffp-contract=off"]):
        enabled = opt == ["-ffp-contract=on"]
        arch_args = ["-mfma"] if arch=="x86_64" else [f"--target={arch}-linux-gnu"]
        run(AIRCC, *arch_args, "-O2", "-ffreestanding", *opt, "-c", source, "-o", obj)
        if not enabled:
            controls.append(obj.read_bytes())
        dump = run(objdump, "-Dr", "--section=.text", obj)
        labels = list(re.finditer(r"(?m)^[0-9a-f]+ <([a-z0-9_]+)>:$", dump))
        symbols = {label[1]: dump[label.end():labels[i+1].start() if i+1<len(labels)
                                  else len(dump)] for i,label in enumerate(labels)}
        for w in (32,64):
            for kind in ("direct","neg","sub","ordinary","unused","separate","volatile","call","reversed","cast"):
                body = symbols[f"{kind}{w}"]
                fused = re.findall(r"\b(?:vfmadd213s[sd]|fmadd(?:\.[sd])?)\s",body)
                assert len(fused) == (enabled and kind in ("direct","neg","sub","unused")), (
                    arch, opt, kind, body)
                assert not re.search(r"\bR_\w+\s+fmaf?\b",body), body
                if kind in ("ordinary","separate","volatile","call","reversed","cast"):
                    assert re.search(r"\b(?:mulss|mulsd|fmul(?:\.[sd])?)\s",body), body

        reference = ORACLE.replace("int main(void) {","""
float opaque32(float x) { return x; }
double opaque64(double x) { return x; }
extern float sub32(float,float,float);
extern double sub64(double,double,double);
__attribute__((noinline,noclone)) static float seq32(float a,float b,float c) { volatile float p=a*b; return p+c; }
__attribute__((noinline,noclone)) static double seq64(double a,double b,double c) { volatile double p=a*b; return p+c; }
int main(void) {
#if defined(AIR_TARGET_X64_FMA)
  if (!__builtin_cpu_supports("fma") || !__builtin_cpu_supports("avx")) return 77;
#endif
""")
        if not enabled:
            reference = reference.replace("TRY(float,32,fmaf","TRY(float,32,seq32")
            reference = reference.replace("TRY(double,64,fma","TRY(double,64,seq64")
            # An unused ordinary unfused expression need not be evaluated
            # by AIRcc's default native fenv policy.
            reference = re.sub(r"    /\* A discarded result.*?return 4;\n","",
                               reference,flags=re.S)
        reference = reference.replace("        TRY(double,64,","""
        if (n) {
          float x=sub32(v32[i][0],v32[i][1],v32[i][2]);
          float y=neg32(v32[i][0],v32[i][1],v32[i][2]);
          double a=sub64(v64[i][0],v64[i][1],v64[i][2]);
          double b=neg64(v64[i][0],v64[i][1],v64[i][2]);
          if (!same32(x,y)||!same64(a,b)) return 8;
        }
        TRY(double,64,""")
        oracle.write_text(reference)
        cc_args = ([] if arch=="x86_64" else ["-static"]) + (
            ["-DAIR_TARGET_X64_FMA"] if arch=="x86_64" and enabled else [])
        run(cc, "-O2", "-frounding-math", "-ffp-contract=off", "-fno-builtin",
            *cc_args, oracle, obj, "-lm", "-o", exe)
        status = sp.run([*vm,exe],timeout=30).returncode
        if status==77 and arch=="x86_64":
            return False
        assert status==0,(arch,opt,status)
    assert controls[0]==controls[1]==controls[2],f"{arch} default/off object changed"
    if arch=="x86_64":
        for args in ([],["-mfma","-mno-avx"]):
            run(AIRCC,"-O2","-ffreestanding","-ffp-contract=on",
                *args,"-c",source,"-o",obj)
            assert "vfmadd" not in run(objdump,"-Dr","--section=.text",obj)
    print(f"{arch}: same-expression contraction, all rounding modes and default/off byte equality")
    return True


def main():
    any_target=False
    with tempfile.TemporaryDirectory(prefix="air-fma-contract-") as tmp:
        work=Path(tmp)
        f,o=work/"invalid.c",work/"invalid.o"
        f.write_text("float f(float a,float b,float c){return a*b+c;}\n")
        for args in (["-ffp-contract=fast"],["-ffp-contract=on","-fsignaling-nans"]):
            p=sp.run([AIRCC,*args,"-c",f,"-o",o],capture_output=True,timeout=30)
            assert p.returncode and b"-ffp-contract" in p.stderr and not o.exists(),p.stderr
        for pragma in ("FENV_ACCESS ON","FP_CONTRACT OFF"):
            f.write_text(f"#pragma STDC {pragma}\nfloat f(float a,float b,float c){{return a*b+c;}}\n")
            p=sp.run([AIRCC,"-ffp-contract=on","-c",f,"-o",o],capture_output=True,timeout=30)
            assert p.returncode and b"cannot be combined" in p.stderr and not o.exists(),p.stderr
        for arch in ("x86_64","aarch64","riscv64"):
            prefix="" if arch=="x86_64" else arch+"-linux-gnu-"
            cc,objdump=shutil.which(prefix+"gcc"),shutil.which(prefix+"objdump")
            vm=[] if arch=="x86_64" else [shutil.which("qemu-"+arch)]
            if not cc or not objdump or None in vm:
                continue
            if vm and not Path(run(cc,"-print-file-name=libm.a").strip()).is_file():
                continue
            any_target |= run_target(work,arch,cc,objdump,vm)
    return 0 if any_target else 77


if __name__=="__main__":
    raise SystemExit(main())
