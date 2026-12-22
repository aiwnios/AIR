#!/usr/bin/env python3
"""Native C23 source-posits: storage, identity and private SysV by-value ABI."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def must(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def run(*args):
    return subprocess.run(args, text=True, capture_output=True, timeout=30)


def main():
    cc = Path(sys.argv[1]).resolve()
    fixture = Path(__file__).with_name("storage.c")
    native = ("-std=gnu23",)
    need_body = "must be defined in this translation unit"
    private = "require a static, fixed SysV prototype"
    wrong = "incompatible assignment"
    cases = {
        "width": ("void f(void){_Posit32 a={}; _Posit64 b=a;}", wrong),
        "integer-to-posit": ("void f(void){_Posit32 a=0u;}", wrong),
        "posit-to-integer": ("unsigned f(void){_Posit32 a={}; return a;}", wrong),
        "posit-to-float": ("float f(void){_Posit32 a={}; return a;}", wrong),
        "representation-width": ("void f(void){__builtin_air_posit32_from_bits(1ul);}", "matching unsigned"),
        "representation-signed": ("void f(void){__builtin_air_posit32_from_bits(1);}", "matching unsigned"),
        "representation-type": ("void f(void){__builtin_air_posit64_to_bits(1ul);}", "matching posit"),
        "mixed-posit-arithmetic": ("void f(void){_Posit32 a={}; _Posit64 b={}; a+b;}", "same posit type"),
        "mixed-integer-arithmetic": ("void f(void){_Posit32 a={}; a*1u;}", "same posit type"),
        "mixed-float-arithmetic": ("void f(void){_Posit32 a={}; a-=1.0;}", "same posit type"),
        "mixed-division": ("void f(void){_Posit32 a={}; _Posit64 b={}; a/b;}", "same posit type"),
        "mixed-compound-division": ("void f(void){_Posit32 a={}; a/=1u;}", "same posit type"),
        "remainder": ("void f(void){_Posit32 a={}; a%a;}", "unsupported posit operator"),
        "unary-complement": ("void f(void){_Posit32 a={}; ~a;}", "invalid unary operand"),
        "unary-plus-rvalue": ("void f(void){_Posit32 a={}; (+a)=a;}", "modifiable lvalue"),
        "runtime-name": ("unsigned __aircc_posit32_add_v1(unsigned,unsigned);", "reserved for the AIRcc posit runtime"),
        "runtime-asm-name": ('unsigned f(unsigned,unsigned) asm("__aircc_posit32_add_v1");', "reserved for the AIRcc posit runtime"),
        "bitwise": ("void f(void){_Posit32 a={}; a^a;}", "unsupported posit operator"),
        "increment": ("void f(void){_Posit32 a={}; ++a;}", "invalid increment"),
        "mixed-lt-width": ("void f(void){_Posit32 a={}; _Posit64 b={}; a<b;}", "comparison requires two operands of the same posit type"),
        "mixed-le-int": ("void f(void){_Posit32 a={}; a<=0u;}", "comparison requires two operands of the same posit type"),
        "mixed-gt-ieee": ("void f(void){_Posit64 a={}; a>0.0;}", "comparison requires two operands of the same posit type"),
        "mixed-ge-width": ("void f(void){_Posit32 a={}; _Posit64 b={}; b>=a;}", "comparison requires two operands of the same posit type"),
        "mixed-eq-width": ("void f(void){_Posit32 a={}; _Posit64 b={}; a==b;}", "comparison requires two operands of the same posit type"),
        "mixed-ne-width": ("void f(void){_Posit32 a={}; _Posit64 b={}; a!=b;}", "comparison requires two operands of the same posit type"),
        "mixed-eq-int": ("void f(void){_Posit32 a={}; a==0u;}", "comparison requires two operands of the same posit type"),
        "mixed-ne-ieee": ("void f(void){_Posit64 a={}; a!=0.0;}", "comparison requires two operands of the same posit type"),
        "variadic-arg": ("void g(int,...);void f(void){_Posit32 a={};g(1,a);}", "variadic arguments"),
        "va-arg": ("void f(int x,...){__builtin_va_list a;__builtin_va_arg(a,_Posit32);}", "variadic arguments"),
        "variadic-signature": ("static _Posit32 f(int a,...);", private),
        "extern-signature": ("_Posit32 f(_Posit32);", private),
        "missing-definition": ("static _Posit32 f(_Posit32);void g(void){_Posit32 a={};f(a);}", need_body),
        "alternate-abi": ("static _Posit32 __attribute__((ms_abi)) f(_Posit32);", private),
        "alias-escape": ("static _Posit32 f(_Posit32 p){return p;} unsigned g(unsigned) __attribute__((alias(\"f\")));", "through an ELF alias"),
        "asm-symbol": ("static _Posit32 f(_Posit32) __asm__(\"x\");", private),
        "data": ("static _Posit32 a;", "automatic storage"),
        "inferred-data": ("auto a=__builtin_air_posit64_from_bits(1ul);", "automatic storage"),
        "static-literal": ("void f(void){ (static _Posit32){}; }", "automatic storage"),
        "record": ("struct R { _Posit32 a; };", "posit record members"),
        "array": ("void f(void){_Posit32 a[10];}", "arrays of posit"),
        "pointer": ("void f(void){_Posit64 *a;}", "pointer to posit"),
        "address": ("void f(void){_Posit64 p={};(void)&p;}", "address-taking of posit"),
        "function-decay": ("static _Posit32 f(_Posit32); void g(void){(void)f;}", "called directly"),
        "function-pointer": ("_Posit32 (*f)(_Posit32);", "pointer to posit"),
        "callback": ("void f(_Posit32 g(int));", "callback parameters"),
        "atomic": ("void f(void){_Atomic(_Posit32) a;}", "atomic posit"),
        "atomic-specifier": ("void f(void){_Atomic _Posit64 a;}", "atomic posit"),
        "asm-operand": ('void f(void){_Posit32 a={};asm("" : "+r"(a));}', "explicit bit representation"),
        "segment": ("void f(void){__seg_fs _Posit32 a;}", "named address spaces for posit"),
        "nested-function": ("void f(void){_Posit32 g(_Posit32 p){return p;}}", private),
    }
    with tempfile.TemporaryDirectory(prefix="air-posit-types-") as tmp:
        tmp = Path(tmp)
        for level in ("-O0", "-O2"):
            out = tmp / f"native{level[2:]}"
            built = run(cc, "-std=c23", level, fixture, "-o", out)
            must(built.returncode == 0, f"{level}: {built.stderr}")
            r = run(out)
            must(r.returncode == 0, f"{level} positive oracle: {r.returncode} {r.stderr}")
        src = tmp / "negative.c"
        out = tmp / "negative.o"
        for name, (body, expected) in cases.items():
            src.write_text(body + "\n")
            result = run(cc, *native, "-c", src, "-o", out)
            must(result.returncode == 1 and expected in result.stderr and not out.exists(),
                 f"{name}: expected {expected!r}, got {result.returncode} {result.stderr!r}")
        src.write_text("void f(void){_Posit32 a={};}\n")
        for flags in (("-std=gnu17",), ("-emit-llvm", "-S"), ("-flto=thin", "-O2"), ("-flto=full", "-O2"),
                      ("-mabi=ms",), ("-mcmodel=kernel", "-fno-pic")):
            result = run(cc, *flags, "-c", src, "-o", out)
            must(result.returncode == 1 and "posit types require native" in result.stderr and not out.exists(),
                 f"unsupported {flags}: {result.returncode} {result.stderr!r}")
        src.write_text("#if __has_builtin(__builtin_air_posit32_from_bits)\n#error bad feature claim\n#endif\nint x;\n")
        result = run(cc, "-std=gnu17", "-E", src, "-o", os.devnull)
        must(result.returncode == 0, result.stderr)
    print(f"POSIT_SOURCE_TYPES_PASS: O0/O2 x 4096 patterns, {len(cases)} source rejections, 6 mode rejections")


if __name__ == "__main__":
    main()
