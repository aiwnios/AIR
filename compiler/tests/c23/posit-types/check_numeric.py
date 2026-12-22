#!/usr/bin/env python3
"""Native C23 posit literals, conversions, truth and math functions.

Expected words come from the independent Posit Standard (2022) oracle; the
fixture is generated so a mismatch is a real numeric difference, not a
hand-copied constant.
"""
import random
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "posit"))
from oracle import decode, nearest  # noqa: E402


def value(raw, n):
    scale = 8 * n
    nar = 1 << (n - 1)
    if raw == nar:
        return None
    if raw < nar:
        return Fraction(decode(raw, n, scale), 1 << scale)
    return -Fraction(decode(2 * nar - raw, n, scale), 1 << scale)


def fit(x, n):
    return nearest(x * (1 << (8 * n)), n, 8 * n)


def sqrt_expected(raw, n):
    x = value(raw, n)
    if x is None or x < 0:
        return 1 << (n - 1)
    if x == 0:
        return 0
    scale = 8 * n
    lo, hi = 1, (1 << (n - 1)) - 1

    def square(c):
        return Fraction(decode(c, n, scale) ** 2, 1 << (2 * scale))

    if x <= square(lo):
        return lo
    if x >= square(hi):
        return hi
    while hi - lo > 1:
        m = (lo + hi) // 2
        if square(m) <= x:
            lo = m
        else:
            hi = m
    midpoint = Fraction((decode(lo, n, scale) + decode(hi, n, scale)) ** 2,
                        4 << (2 * scale))
    return hi if x > midpoint or (x == midpoint and lo & 1) else lo


def integral_expected(raw, n, op):
    x = value(raw, n)
    if x is None:
        return raw
    if op == "trunc":
        i = int(x)
    elif op == "floor":
        i = x.numerator // x.denominator
    elif op == "ceil":
        i = -((-x.numerator) // x.denominator)
    else:
        q, r = divmod(abs(x.numerator), x.denominator)
        if 2 * r >= x.denominator:
            q += 1
        i = q if x >= 0 else -q
    return fit(Fraction(i), n)


def fma_expected(a, b, c, n):
    x, y, z = value(a, n), value(b, n), value(c, n)
    if x is None or y is None or z is None:
        return 1 << (n - 1)
    return fit(x * y + z, n)


def f64_bits(x):
    return struct.unpack("<Q", struct.pack("<d", float(x) if x is not None else float("nan")))[0]


def i64_bits(x):
    if x is None:
        return 0
    i = int(x)
    if i < -(1 << 63):
        return 1 << 63
    if i >= (1 << 63):
        return (1 << 63) - 1
    return i & ((1 << 64) - 1)


def u64_bits(x):
    if x is None or x < 0:
        return 0
    return min(int(x), (1 << 64) - 1)


def main():
    cc = Path(sys.argv[1]).resolve()
    rng = random.Random(20221221)
    lines = ["#include <math.h>", "#include <stdbool.h>", "#include <stdint.h>", "#include <stdio.h>",
             "static int failures;",
             "static void check32(unsigned got,unsigned want,int line){if(got!=want)failures+=line;}",
             "static void check64(uint64_t got,uint64_t want,int line){if(got!=want)failures+=line;}",
             "int main(void){"]
    # Native x87 has more precision and exponent range than binary64.
    # Exercise both directions without constant-folding the source value.
    adjacent = Fraction(1) + Fraction(1, 1 << 59)
    bits = fit(adjacent, 64)
    lines += [
        "volatile long double fine=0x1.000000000000002p0L;",
        f"check64(__builtin_air_posit64_to_bits((_Posit64)fine),0x{bits:x}ULL,__LINE__);",
        f"volatile _Posit64 exact=__builtin_air_posit64_from_bits(0x{bits:x}ULL);",
        "if ((long double)exact!=fine) failures+=__LINE__;",
        "volatile long double tiny=-0x1p-6000L;",
        f"check32(__builtin_air_posit32_to_bits((_Posit32)tiny),0x{fit(Fraction(-1, 1 << 6000),32):x}u,__LINE__);",
        f"check64(__builtin_air_posit64_to_bits((_Posit64)tiny),0x{fit(Fraction(-1, 1 << 6000),64):x}ULL,__LINE__);",
    ]
    count = 4
    decimals = ["0.0", "0.5", "1.0", "1.5", "2.0", "3.5", "4.0", "10.0",
                "0.125", "100.0", "0.1", "2.5", "7.0", "0.25",
                "0.1234567890123456789012345678901234567890",
                "123456789012345678901234567890.12345", "1e-30", "1e30",
                "3.14159265358979323846264338327950288419716939937510",
                "6.02214076e23", "1.602176634e-19",
                "1e-6000", "-1e-6000", "7.125e-5000", "-7.125e-5000",
                "1e-90", "-1e-90", "0e-6000", "-0e-6000"]
    for text in decimals:
        exact = Fraction(text)
        lines.append(f"check32(__builtin_air_posit32_to_bits({text}p32),0x{fit(exact,32):x},__LINE__);")
        lines.append(f"check64(__builtin_air_posit64_to_bits({text}p64),0x{fit(exact,64):x},__LINE__);")
        count += 2
    for text in ("0", "1", "2", "7", "255", "1000"):
        exact = Fraction(int(text))
        lines.append(f"check32(__builtin_air_posit32_to_bits({text}p32),0x{fit(exact,32):x},__LINE__);")
        lines.append(f"check64(__builtin_air_posit64_to_bits({text}p64),0x{fit(exact,64):x},__LINE__);")
        count += 2
    # Near 1, adjacent P64 words differ by 2^-59, while float
    # midpoints fall half-way across a step of 2^-23. One P64 step on
    # the rounding sides is invisible to a binary64 intermediate.
    for index in (0, 1, 7, 128):
        lower = Fraction(1) + Fraction(index, 1 << 23)
        midpoint = lower + Fraction(1, 1 << 24)
        for offset in (-1, 0, 1):
            magnitude = midpoint + Fraction(offset, 1 << 59)
            for sign in (1, -1):
                raw = fit(magnitude * sign, 64)
                exact = abs(value(raw, 64))
                up = exact > midpoint or (exact == midpoint and index & 1)
                want = (0x3f800000 + index + up) | (0x80000000 if sign < 0 else 0)
                lines.append(f"{{ volatile _Posit64 p=__builtin_air_posit64_from_bits(0x{raw:x}ULL); "
                             f"float f=(float)p; uint32_t bits; __builtin_memcpy(&bits,&f,4); "
                             f"check32(bits,0x{want:08x}u,__LINE__); }}")
                count += 1
    for n, check, width in ((32, "check32", "unsigned"), (64, "check64", "unsigned long")):
        suffix = "u" if n == 32 else "ull"
        nar = 1 << (n - 1)
        raws = [0, 1, 2, nar - 1, nar, nar + 1, 2 * nar - 1]
        raws += [rng.getrandbits(n) for _ in range(48)]
        ints = [0, 1, 2, 7, -1, -2, -7, 255, -255, 1 << 20, -(1 << 20),
                (1 << 63) - 1, -(1 << 63)]
        ints += [rng.randrange(-(1 << 63), 1 << 63) for _ in range(24)]
        for v in ints:
            want = fit(Fraction(v), n)
            signed = "(-9223372036854775807LL-1)" if v == -(1 << 63) else f"{v}LL"
            lines.append(f"check{ n }(__builtin_air_posit{ n }_to_bits((_Posit{ n })(long long){signed}),0x{want:x},__LINE__);")
            lines.append(f"check{ n }(__builtin_air_posit{ n }_to_bits((_Posit{ n })(unsigned long long){v & ((1<<64)-1)}ULL),0x{fit(Fraction(v & ((1<<64)-1)), n):x},__LINE__);")
            count += 2
        for d in [0.0, 1.0, -1.0, 1.5, -2.25, 100.0, -0.5] + [rng.uniform(-1e6, 1e6) for _ in range(16)]:
            want = fit(Fraction(d), n)
            lines.append(f"check{ n }(__builtin_air_posit{ n }_to_bits((_Posit{ n }){d!r}),0x{want:x},__LINE__);")
            count += 1
        for a in raws:
            x = value(a, n)
            lines.append(f"{{ _Posit{ n } p=__builtin_air_posit{ n }_from_bits(0x{a:x}{suffix});")
            lines.append(f"  if ((long long)p != (long long)0x{i64_bits(x):x}ULL) failures+=__LINE__;")
            lines.append(f"  if ((unsigned long long)p != 0x{u64_bits(x):x}ULL) failures+=__LINE__;")
            lines.append(f"  if ((bool)p != {int(x is not None and x != 0)}) failures+=__LINE__;")
            lines.append(f"  if ((!p) != {int(not (x is not None and x != 0))}) failures+=__LINE__;")
            lines.append("  double d=(double)p; if (*(unsigned long long*)&d != 0x" + f"{f64_bits(x):x}ULL) failures+=__LINE__;")
            lines.append(f"  if (__builtin_air_posit{ n }_to_bits(fabs(p)) != 0x{ (a if x is None else fit(abs(x), n)):x}ULL) failures+=__LINE__;")
            if x is not None and x >= 0:
                lines.append(f"  if (__builtin_air_posit{ n }_to_bits(sqrt(p)) != 0x{sqrt_expected(a, n):x}ULL) failures+=__LINE__;")
            for op in ("trunc", "floor", "ceil", "round"):
                lines.append(f"  if (__builtin_air_posit{ n }_to_bits({op}(p)) != 0x{integral_expected(a, n, op):x}ULL) failures+=__LINE__;")
            count += 12
            lines.append("}")
        for _ in range(32):
            a, b, c = (rng.getrandbits(n) for _ in range(3))
            lines.append(f"check{ n }(__builtin_air_posit{ n }_to_bits(fma(__builtin_air_posit{ n }_from_bits(0x{a:x}{suffix}),"
                         f"__builtin_air_posit{ n }_from_bits(0x{b:x}{suffix}),__builtin_air_posit{ n }_from_bits(0x{c:x}{suffix}))),"
                         f"0x{fma_expected(a, b, c, n):x},__LINE__);")
            count += 1
    for _ in range(32):
        a, b = rng.getrandbits(32), rng.getrandbits(64)
        lines.append(f"check64(__builtin_air_posit64_to_bits((_Posit64)(_Posit32)__builtin_air_posit32_from_bits(0x{a:x}u)),"
                     f"0x{fit(value(a, 32), 64):x},__LINE__);")
        lines.append(f"check32(__builtin_air_posit32_to_bits((_Posit32)(_Posit64)__builtin_air_posit64_from_bits(0x{b:x}ull)),"
                     f"0x{fit(value(b, 64), 32):x},__LINE__);")
        count += 2
    # The canonical conversion clips at 64 bits; the frontend must also
    # saturate to the declared (possibly odd-width) destination.
    for n in (32, 64):
        suffix = "u" if n == 32 else "ull"
        for ty, width, signed in (("signed char", 8, True),
                                  ("unsigned char", 8, False),
                                  ("short", 16, True),
                                  ("unsigned short", 16, False),
                                  ("int", 32, True), ("unsigned", 32, False),
                                  ("signed _BitInt(7)", 7, True),
                                  ("unsigned _BitInt(7)", 7, False),
                                  ("signed _BitInt(33)", 33, True),
                                  ("unsigned _BitInt(33)", 33, False)):
            upper = (1 << (width - signed)) - 1
            lower = -upper - 1 if signed else 0
            cast = "long long" if signed else "unsigned long long"
            for x in (lower - 1, lower, lower + 1, Fraction(-7, 2),
                      Fraction(7, 2), upper - 1, upper, upper + 1):
                raw = fit(Fraction(x), n)
                want = max(lower, min(upper, int(value(raw, n))))
                lines.append(f"{{ volatile _Posit{n} v=__builtin_air_posit{n}_from_bits(0x{raw:x}{suffix}); "
                             f"if (({cast})({ty})v!={want}LL) failures+=__LINE__; }}")
                count += 1
    # A P64 keeps more bits than binary64: narrowing straight to F32 (or
    # widening to F80) must round once, never through double.
    lines += [
        "  {",
        "    _Posit64 p=__builtin_air_posit64_from_bits(0x4000000800000002ull);",
        "    float f=(float)p;",
        "    if (*(unsigned*)&f != 0x3f800001u) failures+=__LINE__;",
        "    if ((long double)p != 0x1.0000010000000040p0L) failures+=__LINE__;",
        "  }",
        # A long double input must not be narrowed to binary64 first.
        "  check64(__builtin_air_posit64_to_bits((_Posit64)0x1.0000000000000802p0L),"
        "0x4000000000000040ull,__LINE__);",
    ]
    # A single printf with many posit conversions keeps every formatted
    # string live at once; it must match the same conversions one by one.
    bulk = ["  {"]
    for i in range(33):
        bulk.append(f"    _Posit64 p{i}=__builtin_air_posit64_from_bits(0x{0x4000000000000000 + (i << 40):x}ull);")
    bulk.append('    printf("BULK");')
    bulk.append('    printf("' + " %R" * 33 + '", ' + ",".join(f"p{i}" for i in range(33)) + ");")
    bulk.append('    printf("\\n");')
    bulk.append('    printf("SPLIT");')
    for i in range(33):
        bulk.append(f'    printf(" %R",p{i});')
    bulk.append('    printf("\\n");')
    bulk.append("  }")
    lines += bulk
    lines += [
        '  printf("R32 %r\\n", (_Posit32)1.5);',
        '  printf("R64 %R\\n", (_Posit64)2.25);',
        '  printf("RNAR %r %R\\n", __builtin_air_posit32_from_bits(0x80000000u),',
        '         __builtin_air_posit64_from_bits(0x8000000000000000ul));',
        '  printf("RFLAG %10r|\\n", (_Posit32)1.0);',
        "  return failures;", "}"]
    source = "\n".join(lines) + "\n"
    with tempfile.TemporaryDirectory(prefix="air-posit-numeric-") as tmp:
        tmp = Path(tmp)
        c = tmp / "numeric.c"
        c.write_text(source)
        for level in ("-O0", "-O2"):
            divide = tmp / f"divide{level[2:]}"
            built = subprocess.run([cc, "-std=c23", level, HERE / "divide_identity.c",
                                    "-o", divide], text=True, capture_output=True, timeout=120)
            if built.returncode:
                raise SystemExit(f"{level}: could not build posit division regression: {built.stderr}")
            run = subprocess.run([divide], text=True, capture_output=True, timeout=60)
            if run.returncode:
                raise SystemExit(f"{level}: posit division identities failed:\n{run.stdout}{run.stderr}")

            out = tmp / f"numeric{level[2:]}"
            built = subprocess.run([cc, "-std=c23", level, c, "-o", out],
                                   text=True, capture_output=True, timeout=120)
            if built.returncode:
                raise SystemExit(f"{level}: {built.stderr}\n{source[:4000]}")
            run = subprocess.run([out], text=True, capture_output=True, timeout=60)
            if run.returncode:
                raise SystemExit(f"{level}: posit numeric mismatch code {run.returncode}")
            for expected in ("R32 1.5", "R64 2.25", "RNAR NaR NaR", "RFLAG " + " " * 9 + "1|"):
                if expected not in run.stdout:
                    raise SystemExit(f"{level}: missing {expected!r} in {run.stdout!r}")
            printed = {line.split(maxsplit=1)[0]: line.split(maxsplit=1)[1]
                       for line in run.stdout.splitlines()
                       if line.startswith(("BULK", "SPLIT"))}
            if printed.get("BULK") != printed.get("SPLIT"):
                raise SystemExit(f"{level}: printf ring reused a live string: {printed!r}")
    print(f"POSIT_NUMERIC_PASS: {count} literal/conversion/truth/math cases at O0 and O2")


if __name__ == "__main__":
    main()
