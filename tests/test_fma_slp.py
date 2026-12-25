"""Private-frame FMA accumulation: actual packed code, fenv and declines."""
import re
import shutil
import subprocess as sp
import tempfile
from pathlib import Path

from test_risc_fma import AIR, AIRCC, run


def function(ty, n, mode):
    name=f"{mode}{n}"
    rows=[f"void {name}({ty} *out,const {ty} *x,const {ty} *y,const {ty} *z){{",
          f"  {ty} a[{n}],b[{n}],"+f"c[{n+1 if mode=='overlap' else n}],d[{n}];"]
    if mode=="volatile":
        rows[1]=f"  {ty} a[{n}],b[{n}],d[{n}]; volatile {ty} c[{n}];"
    for array,p in (("a","x"),("b","y"),("c","z")):
        for i in range(n+(mode=="overlap" and array=="c")):
            rows.append(f"  {array}[{i}]={p}[{i}];")
    if mode=="overlap":
        rows.extend(f"  c[{i+1}]=c[{i}]*b[{i}]+c[{i+1}];" for i in range(n))
    elif mode=="independent":
        rows.extend(f"  d[{i}]=a[{i}]*b[{i}]+c[{i}];" for i in range(n))
    else:
        indexes=reversed(range(n)) if mode=="reverse" else range(n)
        rows.extend(f"  c[{i}]=a[{i}]*b[{i}]+c[{i}];" for i in indexes)
    for i in range(n):
        array="d" if mode=="independent" else "c"
        rows.append(f"  out[{i}]={array}[{i+(mode=='overlap')}];")
    rows.append("}")
    return "\n".join(rows)


def oracle_for(ty,n,lib):
    functions=("packed","independent","overlap","reverse")
    decls="\n".join(f"extern void {mode}{n}({ty}*,const {ty}*,const {ty}*,const {ty}*);"
                    for mode in functions)
    scale=("-126" if n==4 else "-1022")
    sub=("-24" if n==4 else "-53")
    eps=("-13" if n==4 else "-27")
    limit="FLT_MAX" if n==4 else "DBL_MAX"
    return decls+f"""
static int check{n}(void) {{
  void (*ops[])({ty}*,const {ty}*,const {ty}*,const {ty}*)={{
    packed{n},independent{n},overlap{n},reverse{n}
  }};
  static const {ty} vectors[][3]={{
    {{1+({ty})0x1p{eps},1-({ty})0x1p{eps},-1}}, {{1,1,({ty})0x1p{sub}}},
    {{0,2,-0.0}}, {{-0.0,1,-0.0}}, {{0x1p{scale},0x1p{sub},0}},
    {{{limit},2,0}}, {{INFINITY,0,1}}, {{INFINITY,1,-INFINITY}}, {{NAN,1,2}},
    {{0x1.34561p+4,-0x1.2345p-9,0x1.6f4a1p+2}}
  }};
  for(unsigned test=0;test<48;test++){{
    {ty} a[{n}],b[{n}],c[{n+1}],expected[{n}],result[{n}];
    for(unsigned j=0;j<{n};j++){{
      unsigned pick=(test+j*3)%10;
      a[j]=vectors[pick][0]; b[j]=vectors[pick][1]; c[j]=vectors[pick][2];
    }}
    c[{n}]=vectors[(test+4)%10][2];
    for(unsigned op=0;op<4;op++){{
      feclearexcept(FE_ALL_EXCEPT);
      for(unsigned j=0;j<{n};j++)
        expected[j]=op==2 ? {lib}(j?expected[j-1]:c[0],b[j],c[j+1]) :
                              {lib}(a[j],b[j],c[j]);
      int flags=fetestexcept(FE_ALL_EXCEPT);
      feclearexcept(FE_ALL_EXCEPT);
      ops[op](result,a,b,c);
      if(fetestexcept(FE_ALL_EXCEPT)!=flags)return (int)(10+op);
      for(unsigned j=0;j<{n};j++)
        if(memcmp(&expected[j],&result[j],sizeof result[j])&&
           !(isnan(expected[j])&&isnan(result[j])))return (int)(30+op);
    }}
  }}
  return 0;
}}
"""


def check_typed(work, cc):
    # For featureless output, NEON supports both modes; SSE2 only supports
    # separately rounded mul+add. Neither RV64GC nor NEON has the 256-bit form.
    text = work / "typed.air"
    def source(width, mode):
        return f"""fn packed u64 u64 u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = arg u64 0 0 0 0 2
3 = v128_fma_accum_mem u64 0 1 2 {width} {mode}
ret 3
"""
    for width, mode in ((1, 0), (4, 2)):
        text.write_text(source(width, mode))
        assert sp.run([AIR, "check", text], capture_output=True, timeout=30).returncode
    assembly = {"aarch64": [".text"], "x64-sysv": [".text"]}
    for width in (4, 8):
        for mode in (0, 1, 32, 33):
            text.write_text(source(width, mode))
            run(AIR, "check", text)
            for target in ("aarch64", "rv64", "x64-sysv"):
                out = work / f"{target}-{width}-{mode}.bin"
                p = sp.run([AIR, "emit", target, text, out], capture_output=True, timeout=30)
                accepted = mode < 32 and (target == "aarch64" or (target == "x64-sysv" and mode == 1))
                if not accepted:
                    assert p.returncode and not out.exists() and b"unsupported on target" in p.stderr, (target, width, mode, p.stderr)
                    continue
                assert p.returncode == 0 and out.stat().st_size, (target, width, mode, p.stderr)
                symbol = f"{'split' if mode else 'fused'}{width}"
                assembly[target] += [".p2align 2", f".globl {symbol}", f"{symbol}:", f'.incbin "{out}"']
                if target == "aarch64":
                    code = out.read_bytes()
                    assert len(code) % 4 == 0
                    # Decode vector opcodes/arrangements but ignore register allocation.
                    words = [int.from_bytes(code[i:i+4], "little") & 0xFFE0FC00 for i in range(0, len(code), 4)]
                    size = (width == 8) << 22
                    ops = [words.count(op | size) for op in (0x4E20CC00, 0x6E20DC00, 0x4E20D400)]
                    assert ops == ([1, 0, 0] if not mode else [0, 1, 1]), (width, mode, ops)

    # The same oracle runs natively for baseline SSE2 split rounding and
    # under QEMU for NEON. NEON admission and shape above do not depend on
    # cross-tool availability.
    oracle = Path(__file__).with_name("packed_fma_oracle.c").resolve()
    for target, asm in assembly.items():
        cross = target == "aarch64"
        compiler = shutil.which("aarch64-linux-gnu-gcc") if cross else cc
        runner = shutil.which("qemu-aarch64") if cross else None
        if cross and (not compiler or not runner or not Path(run(compiler, "-print-file-name=libm.a").strip()).is_file()):
            print("AArch64 typed opcode matrix passed; execution not run (cross GCC/QEMU/static libm unavailable)")
            continue
        harness = work / f"{target}.S"
        harness.write_text("\n".join(asm) + "\n")
        for width in (4, 8):
            exe = work / f"{target}-{width}.exe"
            run(compiler, "-O2", "-frounding-math", "-ffp-contract=off", "-fno-builtin",
                "-Wl,-z,noexecstack", *(["-static", "-DHAS_FUSED"] if cross else []),
                f"-DLANE_BYTES={width}", harness, oracle, "-lm", "-o", exe)
            run(*([runner] if cross else []), exe)
        print(f"{target}: packed typed F32/F64 results, sticky flags, overlapping inputs and returned pointer")


def main():
    cc,objdump=shutil.which("gcc"),shutil.which("objdump")
    if not cc or not objdump:
        return 77
    with tempfile.TemporaryDirectory(prefix="air-fma-slp-") as tmp:
        work=Path(tmp)
        check_typed(work, cc)
        f,obj,oracle,exe=(work/name for name in ("expr.c","expr.o","oracle.c","test"))
        kinds=("packed","independent","overlap","reverse","volatile")
        f.write_text("\n".join(function(ty,n,kind) for ty,n in (("float",4),("double",2))
                               for kind in kinds)+"\n")
        flags=["-mfma","-ffp-contract=on","-fno-trapping-math"]
        for extra in ([],["-ftrapping-math"],["-ffp-contract=off"],
                      ["--no-air-frame-slp"],["-mno-fma"],["-mno-avx"]):
            run(AIRCC,"-O2","-ffreestanding",*flags,*extra,"-c",f,"-o",obj)
            dump=run(objdump,"-Dr","--section=.text",obj)
            labels=list(re.finditer(r"(?m)^[0-9a-f]+ <([a-z0-9_]+)>:$",dump))
            bodies={label[1]:dump[label.end():labels[i+1].start() if i+1<len(labels)
                                  else len(dump)] for i,label in enumerate(labels)}
            for n,lane in ((4,"ps"),(2,"pd")):
                for kind in kinds:
                    body=bodies[f"{kind}{n}"]
                    count=len(re.findall(rf"\bvfmadd231{lane}\s",body))
                    assert count==(not extra and kind=="packed"),(extra,kind,body)
                    scalar=len(re.findall(r"\bvfmadd213s[sd]\s",body))
                    if not extra and kind in ("independent","overlap","reverse"):
                        assert scalar==n,body
                    if extra in (["-ftrapping-math"],["--no-air-frame-slp"]) and kind=="packed":
                        assert scalar==n,body
        oracle.write_text("""
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <string.h>
"""+oracle_for("float",4,"fmaf")+oracle_for("double",2,"fma")+"""
int main(void) {
  if (!__builtin_cpu_supports("fma") || !__builtin_cpu_supports("avx")) return 77;
  int modes[]={FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO};
  for(unsigned i=0;i<4;i++){
    if(fesetround(modes[i]))return 1;
    int x=check4();if(x)return x;
    x=check2();if(x)return x;
  }
  return 0;
}
""")
        for extra in ([],["--no-air-frame-slp"],["-ftrapping-math"]):
            run(AIRCC,"-O2","-ffreestanding",*flags,*extra,"-c",f,"-o",obj)
            run(cc,"-O2","-frounding-math","-ffp-contract=off","-fno-builtin",
                oracle,obj,"-lm","-o",exe)
            rc=sp.run([exe],timeout=30).returncode
            if rc==77:return rc
            assert rc==0,(extra,rc)
    print("x64: packed VFMADD231PS/PD, typed gate, scalar declines, lane results and sticky flags")
    return 0


if __name__=="__main__":
    raise SystemExit(main())
