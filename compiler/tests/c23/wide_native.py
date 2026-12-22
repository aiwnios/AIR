#!/usr/bin/env python3
"""Compare original CIR/AIR wide integer objects with an arbitrary-precision oracle."""
import argparse
import pathlib
import random
import subprocess
import tempfile

WIDTHS = (65, 66, 73, 95, 97, 127, 128)
WORD_MASK = (1 << 64) - 1
OPS = (
    "add", "sub", "mul", "udiv", "umod", "and", "or", "xor", "neg", "not",
    "shl", "shr", "sar", "sdiv", "smod", "ult", "ugt", "ule", "uge",
    "slt", "sgt", "sle", "sge", "eq", "ne", "truth", "cast_narrow_unsigned",
    "cast_narrow_signed", "cast_extend_signed", "cast_extend_unsigned",
    "defined_sadd", "defined_ssub", "defined_smul", "defined_sshl",
    "mixed_unsigned_add", "mixed_signed_add", "mixed_signed_cmp", "mixed_width_compare",
    "mixed_narrow_sign_extension", "mixed_width_wrap_65", "mixed_width_promote_128",
    "bool_cast", "branch_temporary", "compound_narrow_rhs",
)
EXPRS = (
    "a+b", "a-b", "a*b", "a/b", "a%b", "a&b", "a|b", "a^b", "-a", "~a",
    "a<<k", "a>>k", "s>>k", "s/t", "s%t", "a<b", "a>b", "a<=b", "a>=b",
    "s<t", "s>t", "s<=t", "s>=t", "a==b", "a!=b", "!!a", "(unsigned short)a",
    "(short)a", "(S)(short)a", "(U)(unsigned short)a",
    "small_s+small_t", "small_s-small_t", "small_s*small_t", "safe_shift<<k",
    "a+input[0]", "small_s+(input[0]>>1)", "s<input[0]", "a>(unsigned _BitInt(9))b",
    "(signed _BitInt(9))b", "(U65)a+(U65)b", "(((U128)a*(U128)b)>>64)",
    "(_Bool)a", "k&1 ? a+b : a-b", "(mut+=(unsigned short)b)",
)


def signed(value, bits):
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> (bits - 1) else value


def signed_div(a, b):
    q = abs(a) // abs(b)
    return -q if (a < 0) != (b < 0) else q


def words(value):
    return value & WORD_MASK, (value >> 64) & WORD_MASK


def oracle(a, b, k, bits):
    s, t = signed(a, bits), signed(b, bits)
    assert b and not (s == -(1 << (bits - 1)) and t == -1)
    small_s, small_t = signed(a, 16), signed(b, 16)
    safe_shift = (a & 0x7fff) & (((1 << (bits - 1)) - 1) >> k)
    q = signed_div(s, t)
    mask = (1 << bits) - 1
    return (
        a+b, a-b, a*b, a//b, a%b, a&b, a|b, a^b, -a, ~a,
        a << k, a >> k, s >> k, q, s-q*t, a<b, a>b, a<=b, a>=b,
        s<t, s>t, s<=t, s>=t, a==b, a!=b, bool(a), a & 65535,
        small_s, small_s, a & 65535, small_s+small_t, small_s-small_t,
        small_s*small_t, safe_shift << k,
        a+(a&WORD_MASK), small_s+((a&WORD_MASK)>>1), s<(a&WORD_MASK), a>(b&511),
        signed(b,9), (a+b)&((1<<65)-1), ((a*b)&((1<<128)-1))>>64,
        bool(a), a+b if k&1 else a-b, a+(b&65535),
    ), mask


def cases(bits, count):
    rng = random.Random(0x2300 + bits)
    mask = (1 << bits) - 1
    edges = [0, 1, 2, 0x8000, 0xffff, WORD_MASK, 1 << 64,
             (1 << 64) | 1, 1 << (bits - 1), mask >> 1, mask - 1, mask]
    shifts = sorted({0, 1, 15, 31, 32, 63, 64, min(65, bits - 1), bits - 1})
    for i, a in enumerate(edges):
        for j, b in enumerate(edges[1:]):
            if signed(a, bits) == -(1 << (bits - 1)) and signed(b, bits) == -1:
                continue
            yield a, b, shifts[(i * 3 + j) % len(shifts)]
    for i in range(count):
        a = rng.getrandbits(bits)
        b = [rng.getrandbits(bits), rng.getrandbits(64), rng.getrandbits(12), a][i % 4] or 1
        yield a, b, rng.randrange(bits)


def candidate(bits):
    code = [f"""void run{bits}(const unsigned long *input, unsigned k, unsigned long *output) {{
    typedef unsigned _BitInt({bits}) U;
    typedef signed _BitInt({bits}) S;
    typedef unsigned _BitInt(65) U65;
    typedef unsigned _BitInt(128) U128;
    volatile U va = ((U)input[1]<<64) | input[0], vb = ((U)input[3]<<64) | input[2];
    U a=va, b=vb;
    S s=(S)a, t=(S)b, small_s=(short)a, small_t=(short)b;
    S safe_shift=(S)(a & (U)32767 & ((((U)1<<({bits}-1))-1)>>k));
    U tmp,mut=a;
"""]
    for i, expr in enumerate(EXPRS):
        code.append(f"    tmp=(U)({expr});output[{2*i}]=(unsigned long)tmp;"
                    f"output[{2*i+1}]=(unsigned long)(tmp>>64);\n")
    code.append("}\n")
    return "".join(code)


def oracle_c(count, bits_set):
    code = ['#include <stdio.h>\n#include <stdlib.h>\n']
    code += [f"void run{n}(const unsigned long *,unsigned,unsigned long *);\n" for n in bits_set]
    code += [f'#define OUT {2 * len(OPS)}\n']
    code += ['struct Test { unsigned width, shift; unsigned long in[4], out[OUT]; };\n']
    code += ['static const char *names[] = {' + ','.join(f'"{n}"' for n in OPS) + '};\n']
    code += ['static const struct Test cases[] = {\n']
    ncases = 0

    def cwords(data):
        return ','.join(f'0x{x:x}ul' for x in data)

    for bits in bits_set:
        for a,b,k in cases(bits,count):
            out, mask = oracle(a,b,k,bits)
            escaped = cwords(x for v in out for x in words(v & mask))
            code.append(f"{{ {bits}, {k}, {{{cwords(words(a)+words(b))}}}, {{{escaped}}} }},\n")
            ncases += 1
    code += ['''};
int main(void) {
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);i++){
        const struct Test *t=&cases[i];unsigned long result[OUT]={0};
        switch(t->width){
''']
    code += [f"        case {n}: run{n}(t->in,t->shift,result);break;\n" for n in bits_set]
    code += ['''        default:abort();
        }
        for(unsigned j=0;j<OUT;j++)if(result[j]!=t->out[j]){
            fprintf(stderr,"case %u _BitInt(%u) shift %u op %s limb %u: got %lx expected %lx\\n",
                    i,t->width,t->shift,names[j/2],j%2,result[j],t->out[j]);return 1;
        }
    }
    return 0;
}
''']
    return ''.join(code),ncases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to the standalone native aircc")
    parser.add_argument("--host-cc", default="cc", help="builds only the independent oracle harness")
    parser.add_argument("--random", type=int, default=128)
    parser.add_argument("--width", type=int, choices=WIDTHS, action="append")
    parser.add_argument("--opt", action="append")
    args = parser.parse_args()
    bits_set = args.width or WIDTHS
    with tempfile.TemporaryDirectory(prefix="air-wide-native-") as directory:
        root = pathlib.Path(directory)
        (root / "ops.c").write_text("".join(map(candidate,bits_set)), encoding="ascii")
        oracle_src, ncases = oracle_c(args.random,bits_set)
        (root / "oracle.c").write_text(oracle_src, encoding="ascii")
        subprocess.run([args.host_cc,"-O2","-c","oracle.c","-o","oracle.o"],cwd=root,check=True)
        for opt in dict.fromkeys(args.opt or ("-O0", "-O2")):
            subprocess.run([args.cc,"-std=c23",opt,"-c","ops.c","-o","ops.o"],cwd=root,check=True)
            subprocess.run([args.host_cc,"oracle.o","ops.o","-o","test"],cwd=root,check=True)
            subprocess.run([root / "test"],cwd=root,check=True)
            print(f"{opt}: {ncases} operand sets, {ncases*len(OPS)} wide operation checks passed")


if __name__ == "__main__":
    main()
