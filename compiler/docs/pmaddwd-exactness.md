# PMADDWD exactness for the counted-loop vectorizer

`PMADDWD` multiplies adjacent pairs of signed 16-bit lanes and adds each
pair into one 32-bit lane:

    lane_j = a[2j]*b[2j] + a[2j+1]*b[2j+1]      (signed 16 x signed 16)

It is useful for a dot-product reduction `acc += a[i]*b[i]` only if the
pair sum is exact and if the 16-bit interpretation matches the scalar IR.
Both are provable conditions, not assumptions.

## 1. Pair-sum overflow

Each product is in `[-2^30, 2^30]` (`-32768*-32768 = 2^30`, the extreme
positive case). The pair sum is therefore in `[-2^31, 2^31]`. The only
overflowing value is `+2^31`, reached when both products are `2^30`, i.e.
both lanes are `-32768 * -32768`; every other pair fits in `int32_t`.

Sufficient static conditions for no overflow:

- both operands are in `[0, 0x7fff]`: max pair
  `2 * 32767^2 = 2,147,352,578 < 2^31-1`;
- both operands are in `[-16384, 16383]`: `|pair| <= 2*2^28 = 2^29`;
- at most one lane of a pair can be `-32768` on both sides (a value-range
  fact, not a type fact).

## 2. Interpretation

`PMADDWD` always treats lanes as signed. It matches scalar semantics when
the scalar products are of values that are either

- genuine `int16_t` (sign-extended), or
- unsigned values proved `< 0x8000`.

Zero-extended `uint16_t` is **not** enough: `0xffff` is `65535` to the
scalar code but `-1` to `PMADDWD`. A mask `x & 0x7fff` (or a source type of
at most 15 bits) is the cheap proof.

## 3. 64-bit accumulator

If the pair sums are exact, adding each 32-bit lane into a 64-bit scalar
accumulator is exact modulo `2^64`: each lane is sign-extended before the
add, and the scalar loop also sums 64-bit products. A 32-bit lane
accumulator would *not* be exact, because repeated pair sums overflow it;
the accumulator must be widened to 64-bit before accumulation.

## 4. Matcher proposal

Recognize a reduction whose body is

    acc64 = acc64 + sext32(a[i] & 0x7fff) * sext32(b[i] & 0x7fff)

with two 16-bit loads from unit-stride addresses and a 64-bit accumulator
slot. Emit `PMADDWD` for the products, then two widening-accumulate steps
(low/high 32-bit half into 64-bit lanes) and a scalar 64-bit fold. Reject:

- operands without a `& 0x7fff` (or an equivalent proven 15-bit range);
- 32-bit accumulator slots;
- any pair where both lanes can be `-32768 * -32768`.

The current implementation does not emit PMADDWD; this note is the
exactness precondition for doing so.
