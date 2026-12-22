#!/usr/bin/env python3
"""Compare native wide integer/x87 casts with exact rational rounding."""
import argparse
from fractions import Fraction
import pathlib
import random
import subprocess
import tempfile

WORD = (1 << 64) - 1
WIDTHS = (65, 97, 128)


def encode(x):
    sign = 32768 if x < 0 else 0
    x = abs(x)
    if not x:
        return 0, sign
    exponent = x.numerator.bit_length() - x.denominator.bit_length()
    if x < Fraction(2) ** exponent:
        exponent -= 1
    mantissa = round(x * Fraction(2) ** (63 - exponent))
    if mantissa == 1 << 64:
        mantissa >>= 1
        exponent += 1
    return mantissa, sign | (16383 + exponent)


def decode(mantissa, exponent):
    x = Fraction(mantissa) * Fraction(2) ** ((exponent & 32767) - 16383 - 63)
    return -x if exponent & 32768 else x


def values(width, signed, count):
    rng = random.Random(0x87 + width + signed)
    limit = 1 << (width - signed)
    vals = [0, 1, limit - 1, limit - 2, limit - 3]
    for e in range(63, width - signed):
        base = 1 << e
        half = 1 << max(0, e - 64)
        vals += [base + x * half + d for x in (1, 3) for d in (-1, 0, 1)
                 if base + x * half + d < limit]
    vals += [rng.getrandbits(width - signed) for _ in range(count)]
    for i, x in enumerate(vals):
        yield -x if signed and i % 2 else x
    if signed:
        yield -limit


def emit(width, sign):
    name = f"op{width}_{sign}"
    return f"""
void to_{name}(const unsigned long *w, long double *dst) {{
    typedef unsigned _BitInt({width}) Bits;
    typedef {"signed" if sign else "unsigned"} _BitInt({width}) Wide;
    volatile Wide v = (Wide)((Bits)w[1]<<64 | w[0]);
    *dst=(long double)v;
}}
void from_{name}(const long double *src, unsigned long *w) {{
    typedef unsigned _BitInt({width}) Bits;
    typedef {"signed" if sign else "unsigned"} _BitInt({width}) Wide;
    volatile Wide x = (Wide)*src;
    Bits v = (Bits)x;
    w[0]=(unsigned long)v; w[1]=(unsigned long)(v>>64);
}}
"""


def harness(count):
    head = ["#include <string.h>\n#include <stdio.h>\n"]
    groups = []
    nto = nfrom = 0
    for width in WIDTHS:
        for sign in (0, 1):
            name = f"op{width}_{sign}"
            head.append(f"void to_{name}(const unsigned long *,long double *);\n"
                        f"void from_{name}(const long double *,unsigned long *);\n")
            groups.append("""
{
  static const struct { unsigned long in[2], mantissa, back[2];
    unsigned short exp; unsigned flags; } table[] = {
""")
            def pair(v):
                v &= (1 << width)-1
                return f"{{0x{v&WORD:x}ul,0x{v>>64:x}ul}}"
            for v in values(width, sign, count):
                m, e = encode(Fraction(v))
                back = int(decode(m, e))
                valid = (-(1 << (width-1)) if sign else 0) <= back < (1 << (width-sign))
                nto += 1
                nfrom += valid
                groups.append(f"{{{pair(v)},0x{m:x}ul,{pair(back)},{e},{1+2*valid}}},\n")
            for x in (Fraction(3, 4), Fraction(7, 4), Fraction(-3, 4),
                      Fraction(-7, 4) if sign else Fraction(1, 32),
                      Fraction(1, 1<<16400)):
                # The last value is below the smallest normal x87 exponent;
                # use an explicit subnormal mantissa/exponent instead.
                m, e = (1 << 45, 0) if x < Fraction(2) ** -16382 and x > 0 else encode(x)
                groups.append(f"{{{{0,0}},0x{m:x}ul,{pair(int(x))},{e},2}},\n")
                nfrom += 1
            groups.append(f"""  }};
  for(unsigned i=0;i<sizeof(table)/sizeof(table[0]);i++){{
    const unsigned short ex=table[i].exp;
    const unsigned long mt=table[i].mantissa;
    long double val=0;
    unsigned long v[2], got;
    unsigned short exp;
    if(table[i].flags&1){{
      to_{name}(table[i].in,&val);
      memcpy(&got,&val,8);memcpy(&exp,(char*)&val+8,2);
      if(got!=mt||exp!=ex){{fprintf(stderr,"round {name} row %u: %x:%lx != %x:%lx\\n", i,exp,got,ex,mt);return 1;}}
    }}
    if(table[i].flags&2){{
      memcpy(&val,&mt,8);memcpy((char*)&val+8,&ex,2);from_{name}(&val,v);
      if(v[0]!=table[i].back[0]||v[1]!=table[i].back[1]){{
        fprintf(stderr,"truncate {name} row %u\\n",i);return 2;
      }}
    }}
  }}
}}
""")
    return "".join(head + ["int main(void){\n"] + groups + ["return 0;\n}"]), nto, nfrom


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to native aircc")
    parser.add_argument("--host-cc", default="cc")
    parser.add_argument("--random", type=int, default=128)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-wide-x87-") as directory:
        root = pathlib.Path(directory)
        (root / "ops.c").write_text("".join(emit(n,s) for n in WIDTHS for s in (0,1)), encoding="ascii")
        code, nto, nfrom = harness(args.random)
        (root / "oracle.c").write_text(code, encoding="ascii")

        def run(*cmd):
            subprocess.run(cmd, check=True, cwd=root)

        run(args.host_cc, "-O2", "-c", "oracle.c", "-o", "oracle.o")
        for opt in ("-O0", "-O2"):
            run(args.cc, "-std=c23", opt, "-c", "ops.c", "-o", "ops.o")
            run(args.host_cc, "oracle.o", "ops.o", "-o", "test")
            run(root / "test")
            print(f"{opt}: {nto} round-to-nearest-even, {nfrom} truncate-to-integer cases passed")


if __name__ == "__main__":
    main()
