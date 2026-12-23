# AirAA: shared frame-range alias and escape facts

`include/air/air_aa.h` is the single definition of the frame-range reasoning
used by the scheduler, the frame reload cache, LICM and TCO. It is a header-only
set of pure, allocation-free queries; it owns no state and runs no analysis.

The goal is to keep four formerly independent copies of the same interval
logic from drifting apart. In particular, a disjoint result only proves that
two accesses cannot touch the same bytes. It says nothing about object
boundaries: two disjoint frame offsets may still belong to the same C object.

## Model

A *frame range* is a byte interval `[offset, offset + width)` reached through
`AIR_FRAME_ADDR` with a constant offset. `width` is a native access width
(1, 2, 4 or 8). Anything not provably such a range is *unknown*:

- an arbitrary pointer load or store,
- a frame address used at a non-native width,
- a value derived through arithmetic that the caller has not tracked.

Unknown locations conservatively alias everything. Known frame ranges alias
exactly when their intervals overlap.

## API

| Query | Contract |
|---|---|
| `air_aa_frame_range(f, addr, width, out)` | 1 iff `f->v[addr]` is `AIR_FRAME_ADDR` and `width` is 1/2/4/8; fills `out`. |
| `air_aa_mem_range(f, id, out)` | Same for a `AIR_LOAD`/`AIR_STORE`, with width `v->aux & 15`. |
| `air_aa_ranges_overlap(a, b)` | 1 if the byte intervals overlap, 0 if disjoint. Overflow-safe: an unrepresentable end reports overlap. Ignores `known`. |
| `air_aa_ranges_equal(a, b)` | 1 iff both are known and have the same offset and width. |
| `air_aa_ranges_contains(outer, inner)` | 1 iff every byte of `inner` is covered by `outer`. Used to prove a store initializes a whole slot. |
| `air_aa_may_alias(a, b)` | Conservative alias answer: unknown aliases anything; known ranges alias iff they overlap. |
| `air_aa_derive_use(v, da, db, dc)` | Classifies one use of a frame-derived value as none/derived/escape. `da/db/dc` say whether operands `a/b/c` are derived. This is the TCO escape rule. |
| `air_aa_call_may_read_frame(c)` | Always 1 today: a call may read private frame memory unless proven otherwise. |
| `air_aa_call_may_write_frame(c)` | 0 only when the frontend guaranteed `AirCall.frame_read_only`; otherwise 1. |

## Invariants

- All functions are `static inline`, pure, and safe on malformed inputs.
- `air_aa_frame_range` never accepts a width outside 1/2/4/8.
- Interval arithmetic is overflow-safe; an overflow is answered
  conservatively as "may overlap".
- The escape classifier is the historical TCO switch verbatim. Changing it
  changes TCO eligibility.

## Non-goals

- No points-to, heap or call-graph analysis.
- No inference of object boundaries from frame offsets.
- No range inference beyond a direct `AIR_FRAME_ADDR` operand; derived
  pointers stay the caller's responsibility.
- No policy: callers decide whether an unknown range should block a load
  motion, a store elimination or a frame promotion.

## Users

- `src/sched.c`: memory dependence edges in the scheduler.
- `include/air/frame_reload.h`: block-local load forwarding and invalidation.
- `include/air/block_licm.h`: stable frame slots and store overlap.
- `include/air/block_tco.h`: frame-pointer escape classification.

## Tests

`tests/test_air_aa.c` (CTest `air_aa`) covers disjoint, overlapping, nested and
overflowing ranges; equality; containment; unknown/escaped locations; every
escape-use class; and call read/write effects including `frame_read_only`.
