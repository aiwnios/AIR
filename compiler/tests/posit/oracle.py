#!/usr/bin/env python3
"""Independent integer oracle for Posit Standard (2022), §§3.3 and 4.1."""
import argparse
from fractions import Fraction
import functools
import random
import subprocess
import tempfile


@functools.lru_cache(maxsize=16384)
def decode(code, n, scale):
    """Positive encoding, in units of 2**-scale. No host FP."""
    if code == 0:
        return 0
    bits = f"{code:0{n}b}"[1:]
    run = len(bits) - len(bits.lstrip(bits[0]))
    regime = run - 1 if bits[0] == "1" else -run
    exponent = int((bits[run + 1:run + 3] + "00")[:2], 2)
    fraction = bits[run + 3:]
    return int("1" + fraction, 2) << (scale + 4 * regime + exponent - len(fraction))


def nearest(x, n, scale):
    """Find adjacent encodings numerically, not by truncating a packed stream."""
    if not x:
        return 0
    sign = -1 if x < 0 else 1
    x = abs(x)
    lo, hi = 1, (1 << (n - 1)) - 1
    if x <= decode(lo, n, scale):
        raw = lo
    elif x >= decode(hi, n, scale):
        raw = hi
    else:
        while hi - lo > 1:
            m = (lo + hi) // 2
            if decode(m, n, scale) <= x:
                lo = m
            else:
                hi = m
        # The standard inserts the value of the midpoint *encoding* at n+1
        # bits, which need not be the arithmetic mean near the extremes.
        threshold = decode(2 * lo + 1, n + 1, scale)
        raw = hi if x > threshold or (x == threshold and lo & 1) else lo
    return (sign * raw) & ((1 << n) - 1)


def expected(n, op, a, b):
    nar = 1 << (n - 1)
    if a == nar or b == nar:
        return nar
    scale = 8 * n
    def val(raw):
        return decode(raw, n, scale) if raw < nar else -decode((nar * 2) - raw, n, scale)
    x, y = val(a), val(b)
    if op == "+":
        z = x + y
    elif op == "-":
        z = x - y
    elif op == "*":
        z = (x * y) >> scale
    elif op == "/":
        if not y:
            return nar
        z = Fraction(x << scale, y)
    else:
        raise ValueError(op)
    return nearest(z, n, scale)


def cases(n, pairs, rng):
    nar = 1 << (n - 1)
    one = nar >> 1
    mask = 2 * nar - 1
    scale = 8 * n
    # Lower/upper regimes, all exponent boundaries, and nearest neighbors.
    marked = {0, nar, one, nar - 1, 1}
    for bit in range(n - 1):
        for center in (1 << bit, nar - (1 << bit)):
            e = max(0, bit - 3)
            for x in range(-2, 3):
                for v in (center + x, center + x * (1 << e)):
                    marked.add(v & mask)
                    marked.add(-v & mask)
    for a in sorted(marked):
        for b in (0, 1, mask, nar, nar - 1, nar + 1, one, -one & mask, a, -a & mask):
            yield a, b
            yield b, a
    # Tie cases around one and away from it; exercise even/odd and both signs.
    for a in [one + x for x in range(-24, 25)] + [one + rng.randrange(-(one >> 2), one >> 2) for _ in range(512)]:
        half = decode(2 * a + 1, n + 1, scale) - decode(a, n, scale)
        b = nearest(half, n, scale)
        assert decode(b, n, scale) == half
        for offset in (-1, 0, 1):
            for sa in (1, -1):
                for sb in (1, -1):
                    yield sa * a & mask, sb * (b + offset) & mask
    # Explicit non-arithmetic midpoint at the top and bottom; exact ties
    # and adjacent sides can be formed by multiplying by small integers.
    for small in (3, 4, 5, 7, 8, 9):
        x = nearest(small << scale, n, scale)
        for e in (1, 2, nar - 2, nar - 1):
            for sign in (-1, 1):
                yield e * sign & mask, x
    # Tapered quotient ties from maxPos / 4 and minPos / (1/4).
    # Verify the model actually places both exactly on the widened threshold.
    for a, b, low in ((nar - 1, nearest(4 << scale, n, scale), nar - 2),
                      (1, nearest(1 << (scale - 2), n, scale), 1)):
        assert Fraction(decode(a, n, scale) << scale, decode(b, n, scale)) == decode(2 * low + 1, n + 1, scale)
        for offset in (-1, 0, 1):
            for sa in (1, -1):
                for sb in (1, -1):
                    yield sa * a & mask, sb * (b + offset) & mask
    # Cover the full positive regime-zero fast paths across every
    # exponent pair and both ends of each significand, not just near one.
    fraction_bits = n - 5
    half = 1 << (fraction_bits - 1)
    top = 2 * half - 1
    fs = (0, 1, 2, 3, half - 2, half - 1, half, half + 1,
          top - 2, top - 1, top)
    for ea in range(4):
        for eb in range(4):
            for fa in fs:
                for fb in fs:
                    yield one | ea << fraction_bits | fa, one | eb << fraction_bits | fb
    for _ in range(pairs):
        a, b = rng.getrandbits(n), rng.getrandbits(n)
        yield a, b
        # Cancellation and common (no exceptional handling) cases.
        yield a, (-a + rng.randrange(-8, 9)) & mask
        yield one + rng.randrange(-(one >> 3), one >> 3), one + rng.randrange(-(one >> 3), one >> 3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", help="Path to the compiled posit_probe executable")
    parser.add_argument("--random", type=int, default=4000, help="Random triples per width")
    parser.add_argument("--no-div", action="store_true", help="Use only +, -, * for subset probes")
    args = parser.parse_args()
    operations = "+-*" if args.no_div else "+-*/"
    rng = random.Random(0xA1BC2022)
    mismatches = count = 0
    with tempfile.TemporaryFile(mode="w+t", encoding="ascii") as values:
        for n in (32, 64):
            for a, b in cases(n, args.random, rng):
                for op in operations:
                    print(n, op, f"{a:x}", f"{b:x}", f"{expected(n, op, a, b):x}", file=values)
                    count += 1
        values.seek(0)
        run = subprocess.Popen([args.runner], stdin=values, stdout=subprocess.PIPE, text=True)
        for line in run.stdout:
            print(line, end="")
            if line.startswith("FAIL "):
                mismatches += 1
        rc = run.wait()
        if rc or mismatches:
            raise SystemExit(f"FAILED ({mismatches} mismatches in {count} vectors, runner exit {rc})")
    print(f"PASS: {count} exact Posit Standard (2022) arithmetic vectors")


if __name__ == "__main__":
    main()
