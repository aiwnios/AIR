#!/usr/bin/env python3
"""Prove native C23 operators and the private compiler-support link ABI."""
import random
import re
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile


def invoke(*args, stdin=None, expected=0):
    cmd = [str(x) for x in args]
    result = subprocess.run(cmd, text=True, capture_output=True, timeout=180, input=stdin)
    if result.returncode != expected:
        raise RuntimeError(f"{cmd}: status {result.returncode} expected {expected}\n"
                           f"{result.stdout}{result.stderr}")
    return result.stdout


def unary_oracle(core):
    sys.path.insert(0,str(core))
    from oracle import expected
    rng=random.Random(3017)
    lines=[]
    count=0
    for bits,macro in ((32,"UINT32_C"),(64,"UINT64_C")):
        sign=1<<(bits-1)
        edge=(0,1,2,sign>>1,(sign>>1)+1,sign-2,sign-1,sign,sign+1,sign+2,2*sign-2,2*sign-1)
        vectors=edge+tuple(rng.getrandbits(bits) for _ in range(128))
        lit=lambda word:f"{macro}(0x{word:x})"
        lines.extend([f"extern uint{bits}_t posit{bits}_plus(uint{bits}_t);",
                      f"extern uint{bits}_t posit{bits}_neg(uint{bits}_t);"])
        values=",".join(f"{{{lit(x)},{lit(expected(bits,'-',0,x))}}}" for x in vectors)
        lines.append(f"static const uint{bits}_t unary{bits}[][2]={{{values}}};")
        count+=2*len(vectors)
    lines.append("static int posit_unary_oracle(void) {")
    for bits in (32,64):
        lines.append(f"  for (unsigned i=0;i<sizeof unary{bits}/sizeof unary{bits}[0];++i) {{"
                     f" if (posit{bits}_plus(unary{bits}[i][0])!=unary{bits}[i][0]) return 81;"
                     f" if (posit{bits}_neg(unary{bits}[i][0])!=unary{bits}[i][1]) return 82;"
                     " }")
    lines.append("  return 0; }")
    return "\n".join(lines)+"\n",count


def comparison_oracle(core):
    sys.path.insert(0,str(core))
    from oracle import decode
    rng=random.Random(3109)
    lines=[]
    count=0
    for bits,macro in ((32,"UINT32_C"),(64,"UINT64_C")):
        sign=1<<(bits-1)
        edge=(0,1,sign-1,sign,sign+1,2*sign-1)
        pairs=[(a,b) for a in edge for b in edge]
        for _ in range(128):
            a,b=rng.getrandbits(bits),rng.getrandbits(bits)
            pairs += [(a,b),(a,a)]
        def decoded(word):
            if word==sign:
                return None
            if word<sign:
                return decode(word,bits,8*bits)
            return -decode(2*sign-word,bits,8*bits)
        lit=lambda word:f"{macro}(0x{word:x})"
        names=("eq","ne","lt","le","gt","ge")
        lines.extend(f"extern int posit{bits}_{name}(uint{bits}_t,uint{bits}_t);" for name in names)
        def comparison_mask(a,b):
            a,b=decoded(a),decoded(b)
            # None represents NaR, ordered before every exact rational.
            a_key=(a is not None,a if a is not None else 0)
            b_key=(b is not None,b if b is not None else 0)
            return sum(value<<i for i,value in enumerate(
                (a_key==b_key,a_key!=b_key,a_key<b_key,a_key<=b_key,a_key>b_key,a_key>=b_key)))
        values=",".join(f"{{{lit(a)},{lit(b)},{comparison_mask(a,b)}}}" for a,b in pairs)
        lines.append(f"static const uint{bits}_t compare{bits}[][3]={{{values}}};")
        count+=len(names)*len(pairs)
    lines.append("static int posit_comparison_oracle(void) {")
    for bits in (32,64):
        lines.append(f"  for (unsigned i=0;i<sizeof compare{bits}/sizeof compare{bits}[0];++i) {{")
        for bit,name in enumerate(names):
            lines.append(f" if (posit{bits}_{name}(compare{bits}[i][0],compare{bits}[i][1])"
                         f"!=(int)((compare{bits}[i][2]>>{bit})&1)) return {84+bit};")
        lines.append(" }")
    lines.append("  return 0; }")
    return "\n".join(lines)+"\n",count


def composed_oracle(core):
    sys.path.insert(0,str(core))
    from oracle import decode, expected
    lines=[]
    count=0
    for bits,macro in ((32,"UINT32_C"),(64,"UINT64_C")):
        nar=1<<(bits-1)
        one=nar>>1
        maxpos=nar-1
        mask=2*nar-1
        two=one+(one>>3)
        four=one+(one>>2)
        quarter=one-(one>>2)
        def key(word):
            if word==nar:
                return False,0
            return (True,decode(word,bits,8*bits)) if word<nar else (True,-decode(2*nar-word,bits,8*bits))
        lit=lambda word:f"{macro}(0x{word:x})"
        cases=((0,one),(0,0),(one,0),(nar,one),(one,nar),(one,two),(one,two^1),
               (maxpos,four),(maxpos,four-1),(1,quarter),
               (1,quarter+1),(mask,quarter),(one+1,one-1))
        lines.append(f"extern uint{bits}_t posit{bits}_chain(uint{bits}_t,uint{bits}_t,uint{bits}_t,unsigned*);")
        inputs=[]
        for a,b in cases:
            q=expected(bits,"-",0,expected(bits,"/",a,b))
            for limit in dict.fromkeys((q,nar,0,((-q)&mask))):
                p=key(q); r=key(limit)
                flags=(p==r)+2*(p<r)+4*(p>=r)
                inputs.append(f"{{{lit(a)},{lit(b)},{lit(limit)},{lit(q)},{flags}}}")
        lines.append(f"static const uint{bits}_t chain{bits}[][5]={{{','.join(inputs)}}};")
        count+=len(inputs)
    lines.append("static int posit_composed_oracle(void) { unsigned pred;")
    for bits in (32,64):
        lines.append(f"for (unsigned i=0;i<sizeof chain{bits}/sizeof chain{bits}[0];++i) {{"
                     f"uint{bits}_t q=posit{bits}_chain(chain{bits}[i][0],chain{bits}[i][1],chain{bits}[i][2],&pred);"
                     f"if (q!=chain{bits}[i][3] || pred!=chain{bits}[i][4]) return {90+bits//32}; }}")
    lines.append("return 0; }")
    return "\n".join(lines)+"\n",count


def main():
    cc = Path(sys.argv[1]).resolve()
    host = sys.argv[2]
    base = Path(__file__).resolve().parent
    core = base.parent.parent / "posit"
    archive = cc.with_name("libaircc-posit.a")
    include = base.parents[2] / "include"
    operations = base / "arithmetic.c"
    runtime = r"__aircc_posit(?:32|64)_(?:add|sub|mul|div)_v1"
    with tempfile.TemporaryDirectory(prefix="air-posit-arith-") as path:
        root = Path(path)
        # Reuse the independent rational/encoding oracle, not the AIR C
        # library's outputs. The deliberately same-named integer wrappers
        # exercise only source-level operators.
        unary,unary_count=unary_oracle(core)
        comparison,comparison_count=comparison_oracle(core)
        composed,composed_count=composed_oracle(core)
        (root / "runner.c").write_text(
            "#include <stdint.h>\n"+unary+comparison+composed+
            "int posit_arithmetic_controls(void);\n"
            "#define main oracle_main\n"
            f'#include "{core / "posit_probe.c"}"\n'
            "#undef main\n"
            "int main(void) { int r=posit_arithmetic_controls(); "
            "if (r) return r+70; r=posit_unary_oracle(); if (r) return r; "
            "r=posit_comparison_oracle(); if (r) return r; "
            "r=posit_composed_oracle(); return r ? r : oracle_main(); }\n")
        # The host-side driver and independently generated vector stream are
        # invariant across AIR optimization tiers. Each tier still compiles
        # its own typed object, links and executes the full oracle separately.
        from oracle import write_vectors, check_runner
        runner = root / "runner.o"
        invoke(host, "-std=c11", "-I", include, "-c", root / "runner.c", "-o", runner)
        with tempfile.TemporaryFile(mode="w+t", encoding="ascii") as values:
            count = write_vectors(values, pairs=512)
            for opt in ("-O0", "-O2"):
                obj = root / "typed.o"
                out = root / "runner"
                invoke(cc, "-std=c23", opt, "-I", include, "-c", operations, "-o", obj)
                syms = [line for line in invoke("readelf", "-Ws", obj).splitlines()
                        if re.search(runtime, line)]
                if len(syms) != 8 or not all({"GLOBAL", "HIDDEN", "UND"} <= set(line.split()) for line in syms):
                    raise RuntimeError(f"expected all eight hidden undefined ABI symbols: {syms}")
                invoke(cc, obj, runner, "-o", out)
                print(opt, check_runner(out, values, count, timeout=180).strip())
                print(f"{opt} PASS: {unary_count} exact unary Posit vectors")
                print(f"{opt} PASS: {comparison_count} exact Posit comparison vectors")
                print(f"{opt} PASS: {composed_count} exact cross-TU composed Posit vectors")
        # Cross-TU object, archive, and DSO routes. The public interface uses
        # ordinary unsigned values, never a posit argument or return.
        invoke("ar", "rcs", root / "typed.a", obj)
        invoke(cc, runner, root / "typed.a", "-o", out)
        invoke(out, stdin="32 / 48000000 40000000 48000000\n64 / 4000000000000000 0 8000000000000000\n")
        invoke(cc, "-shared", obj, "-o", root / "typed.so")
        if re.search(runtime, invoke("readelf", "--dyn-syms", "--wide", root / "typed.so")):
            raise RuntimeError("private posit runtime symbol leaked to the dynamic symbol table")
        invoke(host, runner, root / "typed.so", "-o", out)
        invoke(out, stdin="32 / 48000000 40000000 48000000\n64 / 4000000000000000 0 8000000000000000\n")
        # Unlike the basic operators, conversions extract posit_math.o,
        # which uses libm. Both ordinary and strict DSO links must resolve
        # its dependencies without an explicit -lm on the AIRcc command line.
        convert = root / "convert.c"
        convert.write_text("double decode(unsigned x){return (double)"
                           "__builtin_air_posit32_from_bits(x);}"
                           "int main(void){return decode(0x40000000u)!=1.0;}")
        converted = root / "convert.o"
        invoke(cc, "-O0", "-std=c23", "-c", convert, "-o", converted)
        invoke(cc, converted, "-o", out)
        invoke(out)
        invoke(cc, "-shared", "-Wl,-z,defs", converted, "-o", root / "convert.so")
        invoke(host, converted, archive, "-lm", "-o", out)
        invoke(out)
        invoke(host, runner, obj, archive, "-o", out)
        invoke(out, stdin="32 / 48000000 40000000 48000000\n64 / 4000000000000000 0 8000000000000000\n")
        invoke(cc, "-r", obj, "-o", root / "partial.o")
        if len(re.findall(runtime, invoke("nm", "-u", root / "partial.o"))) != 8:
            raise RuntimeError("relocatable link unexpectedly pulled the compiler-support code")
        # A forwarding spelling must also omit the private runtime. Use
        # dry-run here: the host GCC driver itself only turns off default
        # libraries for its own -r switch, not for -Wl,--relocatable.
        forwarded=subprocess.run([cc, "-###", "-Wl,--relocatable", obj],
                                 text=True, capture_output=True, timeout=30)
        if forwarded.returncode or archive.name in forwarded.stderr:
            raise RuntimeError(f"forwarded partial link kept the runtime: {forwarded.stderr}")
        # Unary plus is a value identity and unary minus is now ordinary AIR
        # two's-complement negation, so neither references the helper.
        unary_obj=root / "unary.o"
        unary_src=root / "unary.c"
        for op in ("+","-"):
            unary_src.write_text(f"unsigned f(unsigned v) {{ "
                                 f"_Posit32 x=__builtin_air_posit32_from_bits(v); "
                                 f"return __builtin_air_posit32_to_bits({op}x); }}\n")
            invoke(cc, "-std=c23", "-O2", "-c", unary_src, "-o", unary_obj)
            names=re.findall(runtime,invoke("nm","-u",unary_obj))
            if names!=[]:
                raise RuntimeError(f"unexpected references for unary {op}: {names}")
        # A regular C link does not extract any runtime archive sections.
        plain = root / "plain.c"
        plain.write_text("int main(void){return 0;}\n")
        invoke(cc, plain, "-o", root / "plain")
        if re.search(runtime, invoke("nm", root / "plain")):
            raise RuntimeError("ordinary C link contains posit runtime symbols")
        # Our support library's dependency must not leak into plain programs
        # even if the caller's linker state requests unconditional DSOs.
        invoke(cc, "-Wl,--no-as-needed", plain, "-o", root / "plain-no-as-needed")
        if "libm.so" in invoke("readelf", "-d", root / "plain-no-as-needed"):
            raise RuntimeError("an ordinary C link acquired a libm dependency")
        # Conversely, a user's explicit libm must not get dropped.
        invoke(cc, "-Wl,--no-as-needed", plain, "-lm", "-o", root / "explicit")
        if "libm.so" not in invoke("readelf", "-d", root / "explicit"):
            raise RuntimeError("the driver's private state changed explicit -lm")
        # Match the otherwise identical executable when the support file is
        # absent. The driver supports external/front-end-only installations.
        (root / "plain-tools").mkdir()
        copy = root / "plain-tools" / "aircc"
        shutil.copy2(cc, copy)
        (copy.parent / "airc23-fe").symlink_to(cc.with_name("airc23-fe"))
        invoke(copy, plain, "-o", root / "plain-no-runtime")
        if (root / "plain").read_bytes() != (root / "plain-no-runtime").read_bytes():
            raise RuntimeError("adding the unused runtime changed an ordinary C executable")
    print("POSIT_OPERATORS_PASS: ordinary C, raw interop, -c, archive, DSO and partial-link isolation")


if __name__ == "__main__":
    main()
