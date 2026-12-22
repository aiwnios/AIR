#!/usr/bin/env python3
"""Check exact rounding of native float/double conversions with wide integers."""
import argparse
from fractions import Fraction
import math
import pathlib
import random
import struct
import subprocess
import tempfile

WIDTHS = (65, 97, 128)
SPECS = (("float", 24, "I", "f"), ("double", 53, "Q", "d"))
WORD = (1 << 64) - 1


def bits(value, precision, uint_format, float_format):
    # Round the bigint as an exact rational, then materialize an already
    # representable result in the host float. Never let Python double-round
    # through its default binary64 type for the binary32 oracle.
    magnitude = abs(value)
    delta = max(0, magnitude.bit_length() - precision)
    mantissa = round(Fraction(magnitude, 1 << delta))
    rounded = math.ldexp(float(mantissa), delta)
    binary = struct.pack("<" + float_format, -rounded if value < 0 else rounded)
    return struct.unpack("<" + uint_format, binary)[0]


def emit(bits_count):
    s = []
    for fp, p, u, f in SPECS:
        for signed in (False, True):
            kind = "signed" if signed else "unsigned"
            base = f"op_{bits_count}_{fp}_{int(signed)}"
            s.append(f"""
{fp} to_{base}(const unsigned long *w) {{
    typedef unsigned _BitInt({bits_count}) Bits;
    typedef {kind} _BitInt({bits_count}) Wide;
    volatile Wide v = (Wide)((Bits)w[1]<<64 | w[0]);
    return ({fp})v;
}}
void from_{base}({fp} f,unsigned long *w) {{
    typedef unsigned _BitInt({bits_count}) Bits;
    typedef {kind} _BitInt({bits_count}) Wide;
    volatile Wide x = (Wide)f;
    Bits v = (Bits)x;
    w[0]=(unsigned long)v; w[1]=(unsigned long)(v>>64);
}}
""")
    return "\n".join(s)


def inputs(count, n, p, signed):
    rng = random.Random(0x2301 + n + 4*p + signed)
    bound = 1 << (n - signed)
    vals = [0, 1, (1 << p)-1, 1 << p, (1 << p)+1, (1 << p)+3,
            (1 << 64)-1, 1 << 64, (1 << 64)+1, bound-1]
    near = min(n - signed - 1, 125)
    for e in range(p, near+1):
        half = 1 << (e-p)
        for k in (-1, 0, 1):
            vals += [(1 << e) + half + k, (1 << e) + 3*half + k]
    vals += [rng.getrandbits(n - signed) for _ in range(count)]
    for i, a in enumerate(vals):
        if a >= bound:
            continue
        if signed and i % 2:
            a = -a
        # C permits undefined behavior outside the floating type's range.
        if p == 24 and abs(a) > ((1 << 24) - 1) << 104:
            continue
        yield a
    if signed:
        yield -bound


def harness(num):
    s = ["#include <string.h>\n#include <stdio.h>\n"]
    groups = []
    total_to = total_from = 0
    proto = []
    for n in WIDTHS:
        for fp, p, u, f in SPECS:
            low = "unsigned int" if p == 24 else "unsigned long"
            for signed in (False, True):
                name = f"op_{n}_{fp}_{int(signed)}"
                proto += [f"{fp} to_{name}(const unsigned long *);",
                          f"void from_{name}({fp},unsigned long *);"]
                vals = []
                lo, hi = (-(1 << (n-1)), (1 << (n-1))-1) if signed else (0, (1 << n)-1)
                for v in inputs(num, n, p, signed):
                    pattern = bits(v,p,u,f)
                    rounded = struct.unpack("<"+f,struct.pack("<"+u,pattern))[0]
                    check_back = lo <= int(rounded) <= hi
                    total_to += 1
                    total_from += check_back
                    vals.append((v, pattern, check_back, int(rounded)))
                for val in (0.25, 0.75, 1.99, -0.75, -1.99 if signed else -0.5):
                    pattern = struct.unpack("<"+u,struct.pack("<"+f,val))[0]
                    vals.append((0, pattern, True, int(val)))
                    total_from += 1
                groups.append(f'''
{{
  static const struct {{unsigned long a[2], f, back[2]; unsigned both;}} group[] = {{
''')
                def pair(v):
                    v &= (1 << n)-1
                    return f"{{0x{v&WORD:x}ul,0x{v>>64:x}ul}}"
                for i,(v, pattern, flip, back) in enumerate(vals):
                    mask = 1 if i < len(vals)-5 else 0
                    mask |= 2 if flip else 0
                    groups.append(f"{{{pair(v)},0x{pattern:x}ul,{pair(back)},{mask}}},\n")
                groups.append(f'''  }};
  for(unsigned i=0;i<sizeof(group)/sizeof(group[0]);i++){{
    {fp} f; {low} expected=group[i].f, got;unsigned long back[2];
    if(group[i].both&1){{
      f=to_{name}(group[i].a);memcpy(&got,&f,sizeof(got));
      if(got!=expected){{fprintf(stderr,"round {name} case %u: %lx != %lx\\n", i,(unsigned long)got,(unsigned long)expected);return 1;}}
    }}
    if(group[i].both&2){{
      memcpy(&f,&expected,sizeof(f));from_{name}(f,back);
      if(back[0]!=group[i].back[0]||back[1]!=group[i].back[1]){{
        fprintf(stderr,"truncate {name} case %u\\n",i);return 2;
      }}
    }}
  }}
}}
''')
    s += [*proto, "\nint main(void){\n", *groups, "return 0;\n}"]
    return "".join(s), total_to, total_from


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to native aircc")
    parser.add_argument("--host-cc", default="cc")
    parser.add_argument("--random", type=int, default=128)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-wide-float-") as directory:
        root = pathlib.Path(directory)
        (root / "ops.c").write_text("\n".join(map(emit, WIDTHS)), encoding="ascii")
        h, nto, nfrom = harness(args.random)
        (root / "oracle.c").write_text(h, encoding="ascii")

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
