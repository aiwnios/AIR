#!/usr/bin/env python3
"""Independent integer oracle for Posit Standard (2022), §§3.3 and 4.1."""
import argparse
from bisect import bisect_right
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


@functools.lru_cache(maxsize=8)
def power_anchors(n, scale):
    """Build numeric search anchors using only the independent decoder.

    Between representable powers of two the significand normally forms a
    uniformly spaced interval. Near the tapered extremes powers can be
    missing; retain only exact matches, and always verify the interpolated
    bracket with the decoder before rounding.
    """
    maximum = (1 << (n - 1)) - 1
    low, high = decode(1, n, scale), decode(maximum, n, scale)
    values, codes = [low], [1]
    lo = 1
    for power in range(low.bit_length(), high.bit_length() - 1):
        target = 1 << power
        hi = maximum
        while hi - lo > 1:
            m = (lo + hi) // 2
            if decode(m, n, scale) <= target:
                lo = m
            else:
                hi = m
        if decode(lo, n, scale) == target:
            values.append(target)
            codes.append(lo)
    values.append(high)
    codes.append(maximum)
    return values, codes


def nearest_ratio(numerator, denominator, n, scale):
    """Quantize an exact rational, independently of the packed encoder."""
    if not numerator:
        return 0
    if denominator < 0:
        numerator, denominator = -numerator, -denominator
    sign = -1 if numerator < 0 else 1
    # All decoded values (including widened midpoints) are integers at the
    # chosen scale. One divmod preserves the exact ordering and tie predicate
    # without repeatedly reducing/comparing a Fraction in a binary search.
    x, remainder = divmod(abs(numerator), denominator)
    values, codes = power_anchors(n, scale)
    # A nonzero rational below minPos saturates to minPos, not zero;
    # abs(numerator) and the sign keep the same rule for negative inputs.
    if x < values[0]:
        raw = codes[0]
    elif x >= values[-1]:
        raw = codes[-1]
    else:
        i = bisect_right(values, x) - 1
        lo, hi = codes[i], codes[i + 1]
        candidate = lo + (x - values[i]) * (hi - lo) // (values[i + 1] - values[i])
        if decode(candidate, n, scale) <= x < decode(candidate + 1, n, scale):
            lo = candidate
        else:
            # Interpolation is only an acceleration, never an assumption on
            # the numeric spacing. Fall back to the original numeric search.
            while hi - lo > 1:
                m = (lo + hi) // 2
                if decode(m, n, scale) <= x:
                    lo = m
                else:
                    hi = m
        # The standard inserts the value of the midpoint *encoding* at n+1
        # bits, which need not be the arithmetic mean near the extremes.
        threshold = decode(2 * lo + 1, n + 1, scale)
        # Since the midpoint is an integer at this scale, the quotient and
        # exact remainder distinguish below, exactly on, and above it.
        above = x > threshold or (x == threshold and remainder != 0)
        tie = x == threshold and remainder == 0
        raw = lo + int(above or (tie and lo & 1))
    return (sign * raw) & ((1 << n) - 1)


def nearest(x, n, scale):
    """Find adjacent encodings numerically, not by truncating a packed stream."""
    return nearest_ratio(x.numerator, x.denominator, n, scale)


def expected(n, op, a, b):
    nar = 1 << (n - 1)
    # NaR is not numeric; propagate it before decoding ordinary words.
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
        return nearest_ratio(x << scale, y, n, scale)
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


def write_vectors(values, pairs=4000, no_div=False):
    """Write the reproducible independent expectations once per test run."""
    operations = "+-*" if no_div else "+-*/"
    rng = random.Random(0xA1BC2022)
    count = 0
    for n in (32, 64):
        for a, b in cases(n, pairs, rng):
            for op in operations:
                print(n, op, f"{a:x}", f"{b:x}", f"{expected(n, op, a, b):x}", file=values)
                count += 1
    return count


def check_runner(runner, values, count, timeout=None):
    """Replay the same exact vector stream against a compiled runner."""
    values.seek(0)
    run = subprocess.run([runner], stdin=values, stdout=subprocess.PIPE,
                         text=True, timeout=timeout)
    print_output = run.stdout
    mismatches = sum(line.startswith("FAIL ") for line in print_output.splitlines())
    if run.returncode or mismatches:
        print(print_output, end="")
        raise SystemExit(f"FAILED ({mismatches} mismatches in {count} vectors, runner exit {run.returncode})")
    return print_output + f"PASS: {count} exact Posit Standard (2022) arithmetic vectors\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", help="Path to the compiled posit_probe executable")
    parser.add_argument("--random", type=int, default=4000, help="Random triples per width")
    parser.add_argument("--no-div", action="store_true", help="Use only +, -, * for subset probes")
    args = parser.parse_args()
    with tempfile.TemporaryFile(mode="w+t", encoding="ascii") as values:
        count = write_vectors(values, args.random, args.no_div)
        print(check_runner(args.runner, values, count), end="")


if __name__ == "__main__":
    main()
