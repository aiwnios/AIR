# Function-level layout (HFSort+)

`--air-fn-layout` orders the functions of one x86-64 translation unit with
HFSort+ over the call graph, puts cold functions in a separate section and
aligns hot entry points. It is opt-in and independent of the block-level
I-cache layout (`--air-icache-layout`, `x64_icache_layout.h`): one moves whole
functions, the other moves basic blocks inside a function, and both can be on
at once.

## Where it applies

The C23 AOT path emits every function of a translation unit into one assembly
stream, so it is the only place where function order is still a choice. The
pass:

- runs only for native x86-64 aircc output;
- keeps the source order when any function uses an explicit section,
  `retain`, `-ffunction-sections`, `-g` debug line tables or inline-assembly
  placement verification (those paths own their physical layout);
- leaves the default pipeline byte-for-byte unchanged when the flag is absent.
  The option is read only after the same decision points as the other
  experimental AIRcc controls.

## Algorithm

`include/air/function_layout.h` is a pure planner over nodes (functions) and
directed call edges:

1. Non-positive and self edges are dropped.
2. Edges are sorted by decreasing weight (ties: caller, then callee).
3. **HFSort chain building**: every function starts as its own chain. An edge
   `u -> v` merges the chain ending at `u` with the chain starting at `v`
   while both endpoints are still free, so hot caller/callee pairs become
   contiguous.
4. **HFSort+ refinement**: a whole chain is moved to the position in another
   chain with the largest adjacency gain (call weight gained at the new
   neighbours minus the displaced adjacency), heaviest chain first, until a
   pass makes no positive move.
5. Chains are ordered by **density** (weight / bytes), not raw weight, so a
   small hot chain outranks a large lukewarm one.
6. Functions whose weight is below a percentage of the hottest weight sink to
   the end of the order and are emitted in `.text.unlikely`; hot entries get
   their requested alignment.

## Weights

A caller with PGO data passes entry counts and the planner treats them like
any other weight. The C23 frontend at this commit has no profile attached, so
it derives static weights: every call site contributes `2^loop_depth`
(natural loops of the CIR CFG), that call flow propagates from external entry
points with damping, and unreachable functions end at weight zero. This is the
documented fallback "static call frequency x loop depth"; feeding PGO counts
only changes the numbers, not the algorithm.

## Native C loop-header alignment

Under `--air-icache-layout`, ordinary native SysV x86-64 ELF C functions pass
the minimum entry alignment that the frontend will actually emit to the block
planner and encoder. They never raise the function's requested alignment.
For example, a 16-byte-aligned symbol can start at any of four phases within a
64-byte cache line. Header padding must not worsen the estimated loop span at
any allowed phase and must improve at least one; padding is at most half the
lesser of the requested header alignment and guaranteed entry alignment.
Normal header padding is also capped at 32 bytes per function.
Unprofiled fallthrough edges are not assumed cold. These are local profitability
checks on estimated contiguous loop size, not a hardware performance guarantee.
Explicit sensitivity-bias experiments are not alignment guarantees. Deferred
JIT compilation does not inherit the ELF guarantee. A distinct producer bit
is required to inspect the alignment byte; legacy generic AIR retains its
original model even if that formerly unused padding is nonzero.

## Experimental selective 16-byte alignment

With both `--air-icache-layout` and `--air-icache-align16`, an ELF function
with an actual 16-byte entry alignment can selectively pad 9–15 bytes
before a small natural-loop header. The estimated loop is at most 128 bytes,
the latch and header are at least four times entry-hot and the latch at
least 10% of the hottest block. The header must be a hot taken target;
PGO counts are preferred when present (a zero profile entry is insufficient).
The extra padding cannot execute on the physical predecessor's fallthrough.
It must reduce the estimated count of 16B fetch quanta and still save a
64B cache-line span in at least one entry phase, worsening none. The existing
32-byte/function cap applies. Failure falls back to the corrected existing
policy. Stronger/unknown entry alignments, direct AIR/JIT, debug and unwind
producers do not get this widening. This is a fetch-span heuristic, not
a CPU-specific decode-throughput guarantee. The explicit-off switch is
`--no-air-icache-align16`; `AIR_X64_ICACHE_SELECTIVE_TRACE=1` logs extra
emitter padding decisions for diagnostics only.

## Experimental cold single-entry preheader alignment

With the prior selective switch, `--air-icache-align16-cold-entry`
permits bounded pad to execute on a cold unique unconditional preheader.
The natural-loop dominator proof must find a single reachable predecessor
outside the header's dominated region, with no alternate successor. It
must be the physical predecessor. Hot latch frequency must be at least
6 times preheader frequency (10 with measured PGO) and header frequency
at least 4 times; the model charges an extra line and up to two NOPs per
entry. Intraloop fallthrough is not admitted. No branch is added.
The same 16B span gain, all-phase 64B guard and total32 cap remain.
Sensitivity-bias experiments do not use this extension. Explicit off
`--no-air-icache-align16-cold-entry` restores strict mode.

## Numeric I-cache layout controls

Native x64 SysV C accepts `--air-x64-icache-align=BYTES` and
`--air-x64-icache-pad=BYTES`. They tune an already active block-layout
pass (explicit or PGO), not function layout or the ELF entry guarantee.
Alignment defaults to 64 bytes: values below 16 disable header padding,
16–64 round up to a power of two, and larger values saturate at 64.
The experimental extra header bias defaults to 0 and saturates at 64.
Inputs are unsigned decimal; the last value of each option wins.

Direct x64 generators continue to honor their existing layout flag.
Unmarked producers use 64/0, ignoring old descriptor padding.
A producer using typed features can initialize `x64_icache_tuning`
and explicitly set `AIR_OPT_FEATURE_ICACHE_TUNING`. No numeric policy
is read from the environment, serialized, or retained by deferred clones.

## Controls

| Control | Meaning |
| --- | --- |
| `--air-fn-layout` / `--no-air-fn-layout` | Enable/disable the pass (frontend and aircc driver). |
| `--air-fn-layout-align=BYTES` | Hot entry alignment in bytes, a power of two from 1 to 4096 (default 64). `16` reproduces the ordinary function alignment; use it to separate ordering effects from alignment effects. |
| `--air-fn-layout-cold=PERCENT` | Cold threshold as a percentage of the hottest weight, from 0 to 100 (default 1). `0` disables the cold split. |

The typed numeric options are read only when the pass is enabled. Repeated
options use the last value; no process-wide optimization environment is read.
These replace `AIR_FN_LAYOUT_ALIGN` and `AIR_FN_LAYOUT_COLD`.

## Measurement

The corpus is the AIRcc C benchmark kit (LZ4, xxHash, zlib, KissFFT, QOI, stb,
minimp3, cJSON, Lua, SQLite scan/index). Each variant is built from the same
sources and linked with the same GCC link line; every run is pinned to one CPU
and interleaved across variants. `perf stat` records cycles, instructions,
L1i misses and loads, and branch misses; text size comes from GNU `size` on
the linked app. A/A is the same binary configuration measured as a separate
arm.

Paired medians over 14+ pairs per workload on the corpus (ratio < 1 is
fewer cycles):

| arm | cycles/base | L1i MPKI | text size |
| --- | ---: | ---: | ---: |
| A/A | 0.9971 | 0.0046 | 1.000 |
| `--air-icache-layout` | 0.9660 | 0.0043 | 1.019 |
| `--air-fn-layout` (64B entries, 1% cold) | 0.9831 | 0.0081 | 1.012 |
| same order, 16B entries | 0.9946 | 0.0065 | 0.990 |
| same order, 32B entries | 0.9852 | 0.0054 | 0.997 |
| no cold split | 0.9897 | 0.0027 | 1.042 |
| both layouts | 0.9596 | 0.0090 | 1.032 |

Function layout is worth ~1-2%, the block pass ~3.4%, and the two together
~4%. Direct block-vs-both pairing gives 0.9973, so the marginal gain on top
of the block pass is not significant. L1i MPKI is a few misses per thousand
instructions and does not move consistently; the cycle ratios are the
signal.

## Limits

- The call graph is per translation unit; cross-TU calls are entry points.
- Indirect calls and function pointers do not create edges, so functions only
  reached through them look cold.
- Sizes are estimated from the CIR shape before emission; they are used only
  for the density ordering.

### Explicit-switch placement (experimental)

`--air-icache-layout --air-icache-switch` additionally admits native SysV ELF
functions with explicit **AIR_SWITCH** exits. It is independent of the
selective 16-byte and cold-entry switches, which retain their existing
padding guards. The switch-only option without layout is a no-op. The
planner accepts at most 8,192 blocks and 65,536 conservative edge slots;
default and case successors are deduplicated, the true predecessor graph
determines dominance/loops, and raw asm, unresolved indirect exits or
invalid edges decline the plan. Empty case-label trampolines remain
explicit CFG nodes. When a switch is emitted in a reordered function,
both passes use explicit switch branches rather than relying on lexical
fallthrough; the second pass checks the exact recorded terminator end,
independent of intervening padding. Existing standalone/direct/JIT and
non-switch placement behavior remains unchanged.

Without a measured per-switch-edge profile, static flow and chain weights
split evenly over distinct destination blocks (not label counts or numeric
key spans). The switch-size estimate is conservative, not the exact encoded
table/tree size. Existing PGO block counts and JNZ probabilities retain
their ordinary meaning, but do not assert measured switch-edge frequencies.
This is a correctness-first placement experiment, not evidence that the
static ordering improves runtime.

The separate switch-layout benchmark used all four explicit options
`--air-icache-layout --air-icache-switch --air-icache-align16
--air-icache-align16-cold-entry`, with early VPlan canonicalization
independently disabled/enabled. Replaying the historical 194296c8 base
and exact candidate on both optimization levels reproduced all four
SQLite switch-enabled object digests. Relinking with identical input
names and harness bytes confirmed that omitting cold-entry changed all
four ELFs; omitting only the strict selective option when cold-entry was
off did not change them. The dispatcher itself retained the same size
under those ablations. The prior opt-ins are therefore retained to
reproduce the measured configuration, not because switch CFG planning
requires them; switch planning can be tested independently. No option
becomes a default.
