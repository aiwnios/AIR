#!/usr/bin/env python3
"""Differential-check posit conversions and elementary functions.

The expected values come from the independent Posit Standard (2022) oracle
in this directory, never from the AIR implementation.
"""
import argparse
import random
import struct
import subprocess
import sys
from fractions import Fraction
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from oracle import decode, nearest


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


def expected(op, n, a, b, c):
    mask = (1 << n) - 1
    nar = 1 << (n - 1)
    x = value(a, n)
    if op == "from_u64":
        return fit(Fraction(a), n)
    if op == "from_i64":
        return fit(Fraction(a - (1 << 64) if a >> 63 else a), n)
    if op == "from_f64":
        d = struct.unpack("<d", struct.pack("<Q", a))[0]
        if d != d:
            return nar
        if d == float("inf"):
            return (1 << (n - 1)) - 1  # maxPos
        if d == float("-inf"):
            return (1 << (n - 1)) | 1  # -maxPos
        return fit(Fraction(d), n)
    if op == "from_posit64":
        v = value(a, 64)
        return nar if v is None else fit(v, n)
    if op == "from_posit32":
        v = value(a, 32)
        return nar if v is None else fit(v, n)
    if op == "to_f64":
        return struct.unpack("<Q", struct.pack("<d", float(x) if x is not None else float("nan")))[0]
    if op == "to_i64":
        if x is None:
            return 0
        i = int(x)
        if i < -(1 << 63):
            return 1 << 63
        if i >= (1 << 63):
            return (1 << 63) - 1
        return i & ((1 << 64) - 1)
    if op == "to_u64":
        if x is None or x < 0:
            return 0
        i = int(x)
        return min(i, (1 << 64) - 1)
    if op == "truth":
        return int(x is not None and x != 0)
    if op == "fabs":
        return nar if x is None else fit(abs(x), n)
    if op == "sqrt":
        return sqrt_expected(a, n)
    if op in ("trunc", "floor", "ceil", "round"):
        if x is None:
            return nar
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
    if op == "fma":
        p, q, r = value(a, n), value(b, n), value(c, n)
        if p is None or q is None or r is None:
            return nar
        return fit(p * q + r, n)
    raise ValueError(op)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", help="Path to the compiled posit_math_probe")
    parser.add_argument("--random", type=int, default=200, help="Random patterns per width")
    args = parser.parse_args()
    rng = random.Random(4242)
    lines = []
    for n in (32, 64):
        nar = 1 << (n - 1)
        edges = [0, 1, 2, nar - 2, nar - 1, nar, nar + 1, nar + 2, 2 * nar - 1]
        integers = [0, 1, 2, 3, 7, 255, 256, 1 << 31, (1 << 63) - 1, 1 << 63,
                    (1 << 64) - 1, -1 & ((1 << 64) - 1), -2 & ((1 << 64) - 1),
                    -(1 << 63)]
        integers += [rng.getrandbits(64) for _ in range(40)]
        for v in integers:
            lines += [f"from_u64 {n} {v:x} 0 0", f"from_i64 {n} {v:x} 0 0"]
        for _ in range(40):
            d = struct.unpack("<d", struct.pack("<Q", rng.getrandbits(64)))[0]
            if d != d or d in (float("inf"), float("-inf")):
                continue
            lines.append(f"from_f64 {n} {struct.unpack('<Q', struct.pack('<d', d))[0]:x} 0 0")
        # Magnitudes below minPos are nonzero even when a host float
        # conversion would underflow. Ordinary small values and true zero
        # must not be changed by this early decision.
        for magnitude in ("1e-6000", "7.125e-5000", "1e-90", "1e-36", "0e-6000"):
            lines += [f"from_text {n} {sign}{magnitude} 0 0" for sign in ("", "-")]
        # Infinities saturate and NaN is NaR.
        for special in (0x7ff0000000000000, 0xfff0000000000000,
                        0x7ff8000000000000, 0xfff8000000000000):
            lines.append(f"from_f64 {n} {special:x} 0 0")
        # Exact rounding thresholds between adjacent posits that binary64 can
        # represent: these are the ties from_f64 must resolve to even.
        scale = 8 * n
        for a in sorted(set(edges + [rng.randrange(nar) for _ in range(64)])):
            if a >= nar - 1:
                continue
            t = Fraction(decode(2 * a + 1, n + 1, scale), 1 << scale)
            d = float(t)
            if d == d and d not in (float("inf"), float("-inf")) and Fraction(d) == t:
                lines.append(f"from_f64 {n} {struct.unpack('<Q', struct.pack('<d', d))[0]:x} 0 0")
        # Systematic patterns as well as random words: every single-bit
        # encoding and its neighbors, and every exponent pair with extreme
        # fractions.
        raws = edges + [1 << b for b in range(n)]
        raws += [(1 << b) + d for b in range(n) for d in (-1, 1)]
        raws += [rng.getrandbits(n) for _ in range(args.random)]
        for a in raws:
            for op in ("to_i64", "to_u64", "to_f64", "truth", "fabs", "sqrt",
                       "trunc", "floor", "ceil", "round"):
                lines.append(f"{op} {n} {a:x} 0 0")
        for _ in range(args.random):
            if n == 32:
                lines.append(f"from_posit64 32 {rng.getrandbits(64):x} 0 0")
            else:
                lines.append(f"from_posit32 64 {rng.getrandbits(32):x} 0 0")
        # NaR is a value of the source format and must convert to NaR, not zero.
        if n == 32:
            lines.append("from_posit64 32 8000000000000000 0 0")
        else:
            lines.append("from_posit32 64 80000000 0 0")
        for _ in range(args.random // 2):
            lines.append(f"fma {n} {rng.getrandbits(n):x} {rng.getrandbits(n):x} {rng.getrandbits(n):x}")
        # Every ordering of the extreme encodings: the addend and the product
        # span the whole exponent range, so their alignment must not overflow.
        for a in edges:
            for b in edges:
                for c in edges:
                    lines.append(f"fma {n} {a:x} {b:x} {c:x}")
    run = subprocess.run([args.runner], input="\n".join(lines) + "\n",
                         text=True, capture_output=True)
    if run.returncode:
        raise SystemExit(run.stderr)
    got = run.stdout.split()
    if len(got) != len(lines):
        raise SystemExit(f"probe returned {len(got)} values for {len(lines)} inputs")
    failures = 0
    for line, word in zip(lines, got):
        op, n, a, b, c = line.split()
        if op == "from_text":
            want = fit(Fraction(a), int(n))
        else:
            n, a, b, c = int(n), int(a, 16) & ((1 << 64) - 1), int(b, 16), int(c, 16)
            want = expected(op, n, a, b, c)
        if word == "unconverted" or int(word, 16) != want:
            failures += 1
            if failures <= 20:
                print(f"FAIL {line}: got {word} want {want:x}")
    if failures:
        raise SystemExit(f"{failures} mismatches in {len(lines)} vectors")
    print(f"PASS: {len(lines)} exact Posit Standard (2022) conversion/math vectors")


if __name__ == "__main__":
    main()
