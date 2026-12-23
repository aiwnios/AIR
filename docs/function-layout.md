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

## Controls

| Control | Meaning |
| --- | --- |
| `--air-fn-layout` / `--no-air-fn-layout` | Enable/disable the pass (frontend and aircc driver). |
| `AIR_FN_LAYOUT_ALIGN` | Hot entry alignment in bytes, capped at 4096 (default 64). `16` reproduces the ordinary function alignment; use it to separate ordering effects from alignment effects. |
| `AIR_FN_LAYOUT_COLD` | Cold threshold as a percentage of the hottest weight (default 1). `0` disables the cold split. |

The environment knobs are read only when the pass is enabled; they exist to
reproduce the alignment-perturbation measurements.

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
