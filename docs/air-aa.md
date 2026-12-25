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

## Pointer-root facts (`AirAaFacts`)

The frame-range query only proves anything about direct `AIR_FRAME_ADDR`
operands. `AirAaFacts` (`include/air/block_aa.h`) adds a second, orthogonal
proof built from source `restrict` permissions:

- A *root* is a `restrict`-qualified `AIR_ARG` slot. `AirFunction.param_restrict`
  carries the permission from the C23 frontend; it is a permission, never a
  proof.
- The body sees a pointer parameter through the private frame home the entry
  block spills it to. A full-width load from that home carries the root only
  when the home has exactly one store and no other (data, call or narrow)
  use.
- `COPY`, `ADD`/`SUB` with a constant, and a single-root `VGET`/`VSET` keep the
  root and, when possible, an exact byte offset.
- A root is *clean* only if no copy of it escapes: stored as data, passed to a
  call, returned, captured by asm/pins/atomics, or merged into an ambiguous
  virtual slot.
- Anything else is root 0 and aliases everything, exactly like an unknown
  frame range. The facts never infer object boundaries.

Queries (`air_aa_access`, `air_aa_access_may_alias`,
`air_aa_access_same_location`) are pure and allocation-free. Two accesses are
disjoint only when:

- both have known frame byte ranges that do not overlap; or
- they have distinct clean restrict roots and at least one access writes
  (C 6.7.3.1: an object modified through one restrict pointer is not
  accessed through an unrelated one); or
- they share one root and both have exact, non-overlapping constant offsets.

Two reads through different roots still may alias: nothing is modified, so
`restrict` promises nothing.

## The strict-alias knob

Fact-based decisions require `AIR_X64_OPT_STRICT_ALIAS` on the function.
AIRcc sets it by default for native x86-64 at O2 and O3. Use
`--no-air-strict-aliasing` to disable it or `--air-strict-aliasing` to
explicitly enable it; the last spelling wins. With it off the compiler
keeps the conservative memory policy. The knob currently enables:

- fact-based memory dependence edges in the scheduler (`src/sched.c`);
- block-local redundant-load elimination over the same facts (the gap where
  no pass consumed alias information for loads).

## GCC compatibility

The C frontend performs **no** type-based alias disambiguation, with or
without the knob, so it is always at least as conservative as GCC's
`-fstrict-aliasing`. `-fno-strict-aliasing` is accepted and is the default
behavior. The knob deliberately does not add TBAA from `AirType`: by the time
AIR exists, the C distinctions GCC's TBAA relies on are erased - union member
accesses (GCC supports type punning through the union type), the character
type exception, and effective types. Distinguishing e.g. integer from
floating accesses at AIR level would silently miscompile union punning that
GCC accepts. Type-based disambiguation would have to be carried from CIR with
union-aware tags; that is not implemented here.

## Tests

- `tests/test_air_aa.c` (CTest `air_aa`): range algebra plus fact fixtures for
  disjoint/overlap/escape/unknown roots, load forwarding, and the scheduler's
  fact-based edge counter.
- `tests/c23/aa_restrict.py` (CTest `air_c23_aa_restrict`): end-to-end
  differential fixtures compiled by GCC and by AIRcc in default, off, and on
  modes. The disjoint function loses one real load at O2/O3; the escape and
  unknown forms stay byte-identical. The suite also checks option ordering.

## Measurements (one host, Linux x86-64)

Corpus builds from the pinned real-project kit, compiled at `-O2 -std=gnu11`
with the same flags per project, knob off vs on. "Instructions" counts
disassembled instruction lines over all objects; text bytes come from
`size(1)`. These are code-generation metrics, not runtime.

| Project | text bytes off | on | delta | instructions off | on | delta |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SQLite 3.46 amalgamation | 1,157,287 | 1,151,575 | -5,712 (-0.49%) | 277,878 | 276,918 | -960 (-0.35%) |
| Lua | 298,293 | 297,985 | -308 (-0.10%) | 77,414 | 77,354 | -60 (-0.08%) |
| TinyCC | 407,546 | 405,992 | -1,554 (-0.38%) | 86,965 | 86,721 | -244 (-0.28%) |

- Knob-off objects are byte-identical to a fresh build of the parent commit
  for all three projects.
- The whole measured delta comes from redundant-load elimination: rebuilding
  with that consumer disabled leaves SQLite's object bytes and instruction
  count unchanged even though the scheduler still drops restrict-disjoint
  memory edges. The scheduler consumption is therefore proven by its unit
  counter, not by code size on this corpus.
- SQLite's 960 instructions are spread over 217 functions (largest:
  `sqlite3VdbeExec` -80, `balance_nonroot` -45, `checkTreePage` -36).
- Runtime outputs matched GCC for SQLite scan/index, the Lua workload and a
  TinyCC self-compile; the TinyCC `tests2` suite passed with the knob-on
  compiler. No runtime speed claim is made from these small code-size deltas.
