# Native e2k scheduling: measurements and decisions

AIR compiles HolyC straight to e2k wide instructions. No x86 dynamic
execution, translated x86 code, x86 flag assist, or fallback enters
this path. Ordinary jumps are used for guest calls and returns. Native
C imports have their own ABI gate.

## What the scheduler already knows

A straight-line packet region has a post-allocation dependency graph.
The scheduler models physical register RAW/WAR/WAW edges, disjoint
private spill slots, ordinary memory ordering, predicate readiness,
CTPR lifetime and the two ALC clusters. A read may share a packet with
a later write of the same GPR because it reads the incoming value.
A RAW dependency cannot. Channel choice is checked by the encoder,
including LTS, ALES and predication space and the store/load channel
exclusions. No scheduling through labels, opaque operations, native
transfers, atomic retry sequences or a window/base change. Keep the
real-packet separation for intersecting store/load #123567, not a
header `nop`. Every generated target still uses its actual RX page
offset to avoid #146897.

One cycle for same-cluster integer forwarding, two across clusters,
does not generalize to all outputs. In particular, `rrd %ip` reaches
an integer add in **two cycles** in ALC0, not one. Integer multiply and
scalar FP arithmetic use the FP unit; the integer consumer pays extra.
A divide/SQRT shares the divider resource. See the [MCST guide][guide]
and [measured timing tables][timing].

## E8C2 calibration

These are isolated experiments on E8C2 rev. 3 at 1.5 GHz with LCC
1.29.16, pinned to CPU 31. Two paired runs reversed order. Default JIT
validation compares results, software stack bounds, and FFI backtraces.
`--measure` reads `%clkr` in the same core before and after each guest
loop, drains the last result, and uses slopes of two trip counts to
subtract fixed entry cost. No QEMU timing is evidence for silicon.
Do not interpret static issue cycles or VLIW slot occupancy as IPC.

| Candidate | Observed result | Decision criterion |
|---|---|---|
| Prepared loop back edge | Counter 12 → 6 cycles/iteration, load/store counter 14 → 8, both exact across all 3 placements × 6 trip-count pairs in both runs. Streaming sum already prepared its long branch each iteration and stayed around 8. | Reuse a prepared target only with a non-clobbering loop body; qualify actual workloads. |
| Co-issue caller's `rrd %ip` instead of forcing a separate region | With the correct latency, 70/70 mixed JIT rows won in both runs. Median delta −9.89%; four live values at depth 32: 1589 → 1257 cycles/chain (guest) and 1620 → 1288 (native leaf). | Keep two-cycle local forwarding and conservatively budget four to the other cluster. Verify packet-PC fixups on real backtraces. |
| Remove explicit terminal control padding | 64/70 JIT cases exactly tied both runs, 4 more within 0.02%. The two deepest 120-live cases moved in opposite directions (guest faster, FFI slower). Recursive images saved 8–32 bytes with no extra ALU or memory ops. | A code-size optimization, not a latency claim. Check application code placement and mixed high-pressure paths. |
| One-hop ready-channel rematching; reverse cluster critical-path score | On 92,877 scheduler regions (434,380 ops) from an instrumented bootstrap, rematching removed one static issue cycle. Cluster-aware tails removed 307 of 612,720. Additional scheduler CPU time was 2–6%. | Don't add unconditional search work for this corpus. Revisit only with a hot, wider trace that benefits. |

The first IP-read prototype still planned a one-cycle RAW edge. It
won 52/70 cases but regressed 18, all at 80–84 live values. Reusing the
hardware timing model reversed those regressions without capping the
number of saved GPRs. The corrected test includes nested frames,
detached tasks, native imports and arithmetic. Use AIR `848cc7c6` for
a pre-optimization comparison. The IP-read change is isolated at
`9d4ff603`.

Reproduce the loop comparison from a native AIR build with
`AIR_ENABLE_E2K_BACKEND=ON`, default linkage and profile disabled:

```sh
lcc -std=gnu11 -O2 -Iinclude -Isrc tools/e2k_retbench/{loop.c,ticks.S}   src/e2k_bridge.c src/e2k_gateway.S build/libair.a -pthread -lm -o loop-test
./loop-test
taskset -c "$CPU" ./loop-test --measure > loop-results.csv
```

`loop-test` checks 108 inputs before interpreting timing. Run the same
source with the baseline and the candidate `libair.a`, on the same core
in reversed order. All three entry offsets are exercised even without
timing. Case 0 counts up; case 1 sums an array; case 2 updates an
external word in a loop that is the function's first AIR block.

The bootstrap trace was a partial compile, not the complete HCRT image.
For terminal compaction the mechanically re-packed regions used
335,323 → 317,213 packets and 4,688,432 → 4,550,656 bytes (−2.94%),
excluding layout padding and region-external packets. A smaller
statically written schedule makes the hardware fill some waits itself.

For a separate **combined prototype** (IP co-issue, loop back edges,
terminal compaction, and one-use address folding), LCC/QEMU v5 built
HCRT2 with zero errors: 6,464,851 → 6,247,891 bytes. Both scratch
images passed the direct SDL/X11 raster oracle (zero differing pixels
on both palettes), sprite movement and editor repaint/save. The size
change cannot be attributed to an individual pass. This was a matched
cross-build of the scheduler experiments, not the native application
benchmark or the newer `Uf` symbol-export gate.

### Control and instruction fetch

A taken `ibranch` costs six extra cycles on these cores. A prepared
`ct` can transfer in one cycle once ready: `disp` needs five cycles of
lead, and an unpredicated ALC0 `movtd` needs nine. An unready transfer
can wait exactly the missing time, unlike a data-dependent ALU replay.
A not-taken conditional transfer after `disp` needs only two cycles of
CTPR lead, although it must still wait for its own predicate. Never read
a CTPR (or normal predicate result) written in the same packet.
Native call/return empties the CTPRs. Ordinary `ct` does not. This makes
a reusable `disp` before a non-clobbering loop or a certified leaf
different from extra delays on every branch.

A prepared single-block loop uses two labels: ordinary entry executes
the preparation, then falls through to a private body. The self-edge
uses only the private body. This keeps jump tables and escaped public
labels correct without assuming a unique incoming CFG edge. Reject
calls, cold bounds reporters and atomic retry transfers in the fast
path. One preparation is not a license to rotate the native window.

`rrd %ip` names its *actual* packet. Keep its ALC0 output, the distinct
64-bit literal in the consumer, and the final safe RX continuation
together. Bind both offsets after layout, then patch the difference.
Do not derive either from the source instruction index.

`ipd` controls how much code an early prepare fetches. On E8C2 the L1I
line is 256 B; no explicit SS at a prepare behaves like a depth of
three such lines. A warm target doesn't benefit from extra depth. A
target in L2 needs roughly twenty cycles of lead to hide the miss.
Do useful work in that window instead of padding to a cache latency.
`pref %iprN,label` can be studied separately; it can keep the target code warm
across a native call but does not prepare a jump ([control-transfer
measurements][ct]). In the native instruction-cache control, prefetch plus
an instant branch matched the already-warm instant branch. After a
384 KiB eviction walk, at 4 cycles of lead it was slower (31 vs 23
cycles), at 24 it helped (32 vs 43), and a prepared `disp/ct` at that
24-cycle lead reached the warm 25-cycle result. This is a reason to
prefer naturally early prepares over inserting an IPR hint everywhere.

## Scope of speculation and prefetch

- Pure, non-trapping scalar work can move if all of its dependencies
  and observable effects remain on the right path. If-conversion can
  remove a branch when both computations are harmless or correctly
  guarded. A normal false predicate has no effect; a diagnostic
  predicate is **not** a normal false predicate.
- Do not silently convert unknown guest loads to `,sm`. MAS 0 is
  semi-speculative and may enter the kernel to fault in a page. A fully
  speculative load can produce a diagnostic tag instead of the original
  exception. To move it before a guard requires a recovery/reload path,
  tag propagation and tag-safe spills, plus proof that moving the access
  won't cross an alias, volatile operation, atomic or foreign call.
  Wrong-path FP can also change the exception/flag behavior. Ordinary
  stores are not speculative address operations. A standalone native guarded load with compensation skipped
  faults under the false guard. A fresh required page replayed once;
  required null, protected and straddling pages still raised SIGSEGV
  on the ordinary reload. A JIT pass would additionally need to prove
  those same properties through scheduling, allocation and recovery;
  the standalone result is not a license to insert speculative loads.
- A distinct advisory prefetch can discard speculative data into
  `%empty`; do not turn it into a demand load. Native MCST compilation
  with `-fno-semi-spec-ld` and explicit locality emits MAS 0x03/0x23/0x43
  or 0x63. An isolated E8C2 check observed no minor page faults for the
  fully speculative hints across 128 untouched pages, versus 128 with
  semi-speculative hints. At 64 MiB tested MAS 0x23, lookahead 64,
  improved linear walking 43.421 → 6.127 cycles per loaded line and
  random gather 55.268 → 19.001. At 4 KiB even the best tested hint hurt.
  This supports explicit, profiled streaming candidates, not global
  automatic insertion or a blanket cache-line-size assumption.
- Ordinary two-operand loads and stores can combine a width-64 address
  sum with the access, without speculation. Require actual single use
  and correct allocation lifetimes for both source operands. Similarly,
  native combined integer ALOPF21 can fold selected arithmetic pairs
  in ALC1 or ALC4. It has different forwarding and ALES costs; test
  before selecting it on a critical path.
- Array prefetch (APB), loop rotation/modulo scheduling, wider packed
  operations and multi-block speculative scheduling deserve separate
  measured kernels. Requires stream/range proof, careful CTPR2 and
  register ownership, alignment, all side exits and callbacks, and a
  correct zero-/short-trip path. No site may fall back on any x86 assist.

[guide]: https://dev.mcst.ru/book/chapter6.html
[timing]: https://github.com/OpenE2K/relcc2/blob/8ec8ee6f12cb84266f004e9d0e18d66c21c86991/spec/isa/timing.md
[ct]: https://github.com/OpenE2K/relcc2/blob/8ec8ee6f12cb84266f004e9d0e18d66c21c86991/spec/isa/control-transfer.md
