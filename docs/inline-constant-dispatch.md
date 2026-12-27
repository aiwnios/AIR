# Inline constant dispatch

Enabled by default in `aircc -O3-aggressive` for native x86-64
SysV C. The last of `--air-inline-constant-dispatch` and
`--no-air-inline-constant-dispatch` wins. Small inlining must be enabled.
Explicit ABI selection, debug, async unwind, PGO, kernel, LTO, CIR dumps
and non-native modes are excluded. The request uses feature ID 38. The
source policy and counters are transient and do not change the CIR wire
format. Add `-S --air-opt-stats` to see per-function counts for switches
selected at newly admitted calls (`sites`) and additional conditional
successors selected inside native inlines (`tests`).

## Scope

The native frontend already admits large private forced-inline templates
when two integer arguments look constant. A smaller helper whose only
control is a switch on one constant can still become a call in a hot loop.
The source inliner still has the direct definition, argument binding,
parameter identity, ordinary linkage checks and the original switch.
Use those before ABI lowering and before the caller can exceed the
backend's SSA limits. Existing callback analysis and full LTO are unchanged.

* Follow a 32-bit integer or enum literal, its negation or an unaliased
  automatic const object through at most eight frames and four same-width
  casts per step. Check the original caller's escape facts, initializer
  whitelist (48 nodes) and non-diagnosing integer evaluator. Traversed
  parameters require direct, read-only value homes. A runtime selector,
  narrowing transfer, volatile or atomic observation cannot supply the key.
  The large-template admission heuristic is never used as proof of a key.
* For a new call, require a direct private `always_inline` void definition
  accepted by the existing native function and ABI checks. Keep the
  recursion, callback, variadic, no-IPA and parameter limits. Admit only
  a single switch on the selector parameter with flat labels and tiny
  structured arms. Reject selector writes or address capture, nested
  switches, loops, ordinary calls, jumps to named labels and asm.
  Check every arm, including unselected ones. Count at most 128 nodes
  for labels and arm bodies, then charge that cost plus parameter and
  setup costs against a separate 768-unit cap per caller. Charging every
  arm against the normal budget displaced other profitable inlines.
* Evaluate all arguments using the normal call path. The current inline
  plan identifies the exact switch and key. Use the existing flat-switch
  emitter for signed ordering, ranges, fallthrough and default. Keep the
  generic definition available to indirect and other callers.
* In already admitted native bodies the same proof can determine an
  equality or inequality edge, including a short-circuit operand. Select
  only the successor after emitting the comparison. Usual effect and
  evaluation order rules still apply. No replacement of mutable memory,
  speculative loads or module-wide argument substitution is involved.

## Reproduction and limits

Run `ctest -R air_c23_inline_constant_dispatch --output-on-failure` in a
native test build, or `python3 -B tests/c23/inline_constant_dispatch.py
/path/to/aircc gcc`. This differential test links a separate host caller,
exercises 10,000 seeded inputs, checks the generic function pointer,
side effects, weak replacement and negative controls, and stresses the cap.

The comparison used AIR `8ca12b197e03fa1b79fd88d8f703cf0c189779f9` and
LZ4 `ebb370ca83af193212df4dcbadcc5d87bc0de2f0`. Compile the same lib/lz4.c
with and without the feature using `-O3-aggressive -std=gnu11 -D_GNU_SOURCE
-march=x86-64 -ffp-contract=off -Ilib -DB_LZ4`. Inspect
`objdump -dr -Mintel --disassemble=LZ4_compress_fast_extState` on the
linked benchmark. The 16 MiB input and ample destination select the
large-input unrestricted path. The table selector arrives via a const
local initialized by a short-circuit expression, then two private helpers.
The function had eight calls to the private table updater before and zero
after, with 61 additional known tests. Its symbol shrank from 10,870 to
7,349 bytes. The table update becomes an indexed 32-bit store.

For comparison, FTLC source `7e83658721a3a8f8b9e15603f3093cfc84bf8e0a`
uses branch-argument relevance and retained size in `src/ir/inline.cpp`,
and agreement across callers in `propagate_constant_arguments` in
`src/ir/constants.cpp`. AIR uses a per-call proof since different callers
can legitimately need different table modes. The symbolized FTLC probe's
89-byte search window matched the archived O3 executable byte for byte.

One in-bounds iteration with a candidate in range and unequal four-byte
prefixes, including the backedge and any called helper, gave these static
path counts. Memory counts exclude implicit stack effects of calls,
returns, pushes and pops.

| Build | Instructions | Explicit reads | Explicit stores |
| --- | ---: | ---: | ---: |
| AIR baseline | 97 | 18 | 7 |
| AIR opt-in | 73 | 21 | 9 |
| FTLC O3 | 24 | 4 | 1 |

AIR still reloads stack temporaries, reads the skip threshold from memory
and shifts by a register count. This comparison motivated promoting the feature to default-on at
`-O3-aggressive`; controlled LZ4 measurements confirmed a ~19% speedup
with `--no-air-inline-constant-dispatch` available as an explicit veto.
