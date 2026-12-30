# Large functions: prove eligibility, then count actual frame traffic

## Exact original comparison

AIR `fb80ff639c1ecbbf6db850109ce2e736e9a2e837`, native SysV x86-64.
CPython 3.15.3 `3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3`; its
ordinary `Python/ceval.c`, same configured headers, computed-goto dispatch,
`-fno-omit-frame-pointer -fno-strict-aliasing -DNDEBUG -g -O3 -std=c11`.
This measures the regular `aircc -c` entry point, not a surrogate IR builder.
A = stock; S = only the private scalar snapshot flag; R = only resource-shaped
unified RA; RS = both. No hot helper/list specialization or opcode-specific
rewrite is involved.

Before scheduling, `_PyEval_EvalFrameDefault` has 4,453 blocks, 65,298 IR
values and 1,699 variables. The old 4,096-block cliff rejected it. The
ordinary cross allocator still did useful work: the fallback was not “no
register allocation.” After lowering the unified candidate has 4,483 blocks
and 196 opaque mutable names. There are 346,221 intersections in which a
mutable name enters a block without a local read-before-write requirement.
Merely raising that block ceiling still overflows the independent 262,144
interval limit and produces the stock object. R verifies all 368,822 intervals;
the admission logic is described in [the budget note](x64-unified-ra-budgets.md).

| Evaluator symbol only | A | S | R | RS |
|---|---:|---:|---:|---:|
| Text bytes, nm -S | 114082 | 113492 | 85925 | 85360 |
| Static instructions | 25295 | 25199 | 21725 | 21632 |
| Prologue stack subtraction (bytes) | 6168 | 5896 | 5560 | 5304 |
| Instructions naming RBP/RSP memory operands, including LEA | 4622 | 4532 | 3208 | 3123 |
| Same count excluding LEA and NOP | 4207 | 4146 | 2793 | 2737 |
| Unconditional JMP / CALL | 2237 / 612 | 2237 / 612 | 2250 / 612 | 2250 / 612 |

Prologue bytes include frontend frame objects; the counts aren't a count of
compiler spills or of dynamic memory transactions. In stock, 4,440 bytes were
already reserved by the producer. For the instance-value type guard,
S captures the exact typed scalar at the memcpy point and removes the private
store/reload for the version. R changes allocation across the whole evaluator.
RS **still** re-fetches, unmasks and re-types the escaped owner and retains the
JE/JMP deopt shape; this is not the GCC memory-compare sequence.

## Isolating generated code from the compiler

Only `ceval.o` was substituted in the exact upstream 201-object interpreter
link. Randomized per-workload rotations (7 each), CPU 6, shared timing lock,
logical sibling 7 approximately 98–100% idle at median. Each invocation ran
the real pyperformance code with its result oracle, with 12 Richards, 160
DeltaBlue or 5 n-body iterations. Numbers below are paired median PMU changes
relative to A: **cycles / instructions (%)**. A/A uses a second run of exactly
the stock executable. The combined result need not equal the sum of the two
isolated changes.

| | A/A | S | R | RS |
|---|---:|---:|---:|---:|
| Richards | −0.16 / 0.00 | +2.49 / −0.88 | −0.38 / −7.33 | −2.42 / −8.21 |
| DeltaBlue | −0.58 / −0.01 | −1.21 / −1.31 | −5.17 / −8.88 | −7.22 / −10.15 |
| n-body | +0.05 / 0.00 | +1.19 / −0.01 | −9.28 / −8.59 | −10.03 / −8.59 |

R won 7/7 cycles pairs for DeltaBlue and n-body, 4/7 for Richards. The smaller
Richards result is not a robust cycle win. The frontend feature is independent
and remains opt-in: the short private-copy sequence is better, but its runtime
impact alone is not uniformly positive. Do not extrapolate these numbers to a
GCC comparison, different AIR revision, or the cost of compiling CPython.

The complete 201-translation-unit executable was also rebuilt with an identical
source timestamp, independently on each arm. R changed just `Python/ceval.o`
and `Objects/obmalloc.o` at the file level. Auditing every executable ELF
section shows that **only ceval changed machine code**. The allocator TU
recorded a different absolute path to the host compiler’s `xmmintrin.h`;
its .text SHA256 stayed identical in A/R/RS. RS also changed `Objects/floatobject.o`,
`Objects/memoryobject.o`, and `Python/perf_jit_trampoline.o`. The interpreter
links all those candidate objects; CPython extension modules/stdlib are the
same control build. In the 21-module upstream subset, the ceval-only A/R/RS
each executed 1,639 tests with 227 skips and the same three failing modules.
The control CPython had intentionally disabled `_testcapi` and
`_testinternalcapi`; those missing modules account for `test_call`,
`test_list`, and `test_sys`. This is not a claim that the entire CPython suite
passes. Independent GCC-oracle matrix: all 44 runs passed (11 workloads from
10 projects, R/RS, O2/O3). R produced identical executables to stock in
all 20 project/tier pairs; the interpreter gains are not independent-project
speedups.

### Whole-interpreter runtime and compiler cost

Five independently shuffled pairs on the 201-TU executable (not a ceval-only
substitution), same workloads/oracles and PMU as above. Paired median
**runtime** percent change (cycles / retired instructions):

| Workload | A/A | R | RS |
|---|---:|---:|---:|
| Richards | +0.65 / 0.00 | −2.75 / −7.33 | −3.92 / −8.21 |
| DeltaBlue | −0.32 / −0.02 | −6.77 / −8.85 | −6.58 / −10.14 |
| n-body | +0.23 / 0.00 | −9.34 / −8.59 | −8.55 / −8.59 |

R won all five pairs on each workload. Richards has the largest noise:
its A/A cycle range is −5.67% to +1.88%, and the eval-only comparison above
did not show a reliable win. CPython's 21-module correctness subset returned
the same outcomes in all three independently linked whole builds as well.

The initial R path spent 31.12% of **the compiler's** sampled time in the two
machine-code bodies for physical recoloring (23.68% + 7.44%; flat profile,
not a call graph). Of 363,623 linked ranges on the evaluator, 350,232 belong
to just 120 objects with at least 64 ranges. Pair refinement did 1,920,274
physical-tree inserts/removes and swap refinement did 3,729,494. Each rejected
large trial could unlink/relink thousands of ranges.

An exact read-only trial leaves the current placement in its tree, tests
interval interference against either a specific endpoint or everything *except*
that endpoint, and changes tree membership only when an exchange wins. The
corresponding counts drop to 10,764 and 5,192 operations (−99.72% over both
refinements). This is not a reduction of 99.72% in elapsed time. The 64-segment
trigger applies only once a bank passes 262,144 entries. The alternative
standalone physical index described below also keeps the original placement.

**Compiler, real ceval translation unit.** Identical GCC Release host flags
(no mimalloc), pinned CPU 6, seven randomized rounds; median child user+system
CPU, wall, peak RSS (MiB), instructions retired in compilation, and output
equivalence:

| Compiler configuration | CPU s | Wall s | Peak MiB | Instructions | ceval.o |
|---|---:|---:|---:|---:|---|
| A: stock fallback | 0.566 | 0.570 | 90.0 | 1.214 B | original |
| R: resource-shape baseline | 1.350 | 1.358 | 130.7 | 3.735 B | optimized |
| R: identical binary rerun | 1.351 | 1.354 | 129.3 | 3.735 B | identical to R |
| R + read-only trials | 0.965 | 0.968 | 131.2 | 2.889 B | identical to R |
| R + physical bins only (prototype) | 1.083 | 1.086 | 131.0 | 3.392 B | identical to R |

Read-only trials recover around 29% of the R compiler CPU, but the optimized
ceval translation unit still costs 71.3% more CPU than A. Peak memory is not
meaningfully reduced. All seven optimized artifacts in every arm have SHA256
`4907af1db0ef005426c75818d154e19e1639d31ae4cbcb5a46cf258aa1475d8f`.
Strict 56-TU/stage native self-host completed for the initial R implementation;
all 59 stage2/3 digests were identical. The read-only helper has a separate
native allocator regression for half-open endpoints, multiple lifetimes per
owner, holes, moves, removals and exhausted probe budget. An independent sanitizer
differential tested 400 deterministic allocation graphs against the previous
physical trial implementation, temporarily enabling the large-bank path on
small graphs for coverage. All colors and bridge bits matched, including
129 accepted pair and 82 accepted swap recolors, with per-coordinate overlap
and physical-mask assertions. The production gate was used for native ceval.


## Why not split every large SSA graph?

Three different operations can be called “splitting.” Adding CFG blocks doesn't
shorten a value live across all the new edges. Independently allocating each
block also gives up the global residency this experiment recovered. A safer
first experiment partitions the **physical occupancy index**, not the logical
CFG: same object, same chosen register on both sides, no new edge copies.
Intervals confined to one coordinate region use that region's tree; longer
intervals stay globally visible. Both trees must be queried; all colored slots
and cross-region interference must still be verified.

A region-local allocator with genuinely different locations per side is a
larger, distinct experiment. Compute live-ins/outs over the actual graph
(including every indirect-target edge), respect the predecessor ordinal of
each phi, and require a verified parallel-transfer program or agreed
canonical home on every crossing edge. Don't put moves before a multi-target
jump if targets need different programs. At unsplittable indirect edges,
either agree on a common location or keep the connected region global.
In this actual graph, 260 blocks have more than 32 successors (maximum 235).
Naively partitioning every 64 layout blocks would cross 60,604 of 65,169
edges; even 256-block regions cut 88.34%. Those are static CFG edges, not
observed runtime transfers. Count dynamic boundary traffic and hot-vs-cold spill costs, not just fewer
intervals in each region. The existing `x64ra_cfg` and edge verifier already
provide global predecessor/split-site provenance: reuse those facts rather
than rebuilding a second SSA or allocator. The global resource guard remains
the bounded fallback for pathological shapes.

**Decision on physical regions:** Of 363,623 linked ranges, 348,865 fit
entirely in one of 256 layout-coordinate bins. The prototype kept spanning
ranges in the global index and verified that global/local intervals agreed;
it did not change SSA semantics or insert boundary spills. In isolation it
cut compiler time relative to R. On top of read-only trials, however, seven
new randomized CPU6 rounds gave 0.9573 s vs 0.9481 s median ceval compile
CPU (paired −0.9%, A/A +0.7%), −1.0% compiler cycles, and less than 0.04%
fewer instructions. All optimized ceval objects remained bit-identical.
That increment on one translation unit does not justify a second indexing
mode and duplicated local/global consistency checks. Retain the simpler
read-only trial; do not turn the bin prototype or an untested region-local
SSA allocator on by default.

## Whole-project compile cost

Compile the 201 TUs linked into the CPython executable with the captured
source flags, not merely the evaluator. Three rotations per TU, four arms in
random order, single CPU 6, shared timing lock, 2,412 successful invocations.
The table reports median paired changes in each sweep’s **sum** of compilation
CPU/wall time; it does not weight all TUs equally or include configure/link.
The timings in this section use original stock AIR `fb80ff63`.

| Compiler / workload | Compile CPU | Compile wall |
|---|---:|---:|
| A/A, all 201 | −0.027% | −0.209% |
| Initial dynamic R, all 201 | +2.099% | +1.900% |
| R with read-only recolor, all 201 | +1.047% | +1.036% |
| R with read-only recolor, 200 outside ceval | −0.003% | +0.009% |
| R with read-only recolor, ceval TU | +75.734% | +75.228% |

The three whole-project CPU changes were +1.047%, +1.110%, +1.031%.
The highest RSS for any single TU remained about 159 MiB in every arm.
The giant evaluator itself still uses additional memory and CPU: this is an
explicit trade for better generated code, not a free compile-time speedup.

## Test-support follow-up

Those three CPython module failures were verified as harness limitations, not
just assumed. An isolated layout supplied the upstream test-only extensions
`_testcapi`, `_testinternalcapi`, and `_testlimitedcapi`, built with host GCC
from the same frozen CPython source. No candidate interpreter was relinked and
no test was edited. Re-running the same 21 modules on each entire original-pin
stock, dynamic-only and combined interpreter now passes: 1,639 tests reported,
31 skipped, zero failures per arm. This includes isolated child interpreters; it
is still a 21-module CPython gate rather than a full CPython test-suite claim.

**Occupancy compression follow-up (isolated 79cb702d prototype, not enabled).**
A sweep of 363,623 linked intervals after assignment found 350,613 successive
same-owner gaps containing no live range from any owner. In a bounded scratch
view during the first physical placement, the prototype removed the globally
empty coordinates and joined touching ranges of the same owner. It then
restored the original interval set before adding children, assigning stack
homes and running the independent verifiers. No CFG edges or phi copies
were changed. The actual initial placement shrank from 368,461 interval
records to 12,633. The resulting evaluator still verified, but register choices
changed slightly (86,055 vs 85,925 text bytes). Five randomized ceval compiler
comparisons gave −0.036% median paired CPU, −0.035% wall, −2.35% compiler
cycles and −2.82% retired compiler instructions, with A/A +0.012% CPU.
The extra scratch construction and original-view restoration erased the
elapsed-time benefit. This is **not** a production change or a runtime gain.
Independent phase timing in the simpler candidate attributed about 94 ms to
initial placement, 73 ms to mutable liveness, and 7 ms to bank verification
on this evaluator. Reducing the number of records alone cannot resolve all
three costs.

## Replay on the newer pass-state backend

The clean replay on main `35adbf4c` built and even passed strict three-stage
bootstrap, but it silently fell back on the actual evaluator. A frequency
lookup after acquiring the physical computed-goto CFG requested another graph
with zero indirect targets. Building that graph fails on JMPI and released
the previously borrowed CSR. Before trusting the allocator gate, verify the
native IR actually enters allocation: fallback can preserve output exactly.

The cache correction derives frequencies and loop information from the physical
graph already validated with its indirect targets. An incompatible compressed
or stale indirect graph is declined without destroying the borrowed object;
a true graph replacement invalidates dependent caches even when edge counts
happen to match. The sanitizer-covered pass-state test and public-driver
regression now cover this: the latter compiles a >4,096-block CFG twice, once
with direct branches and once with four computed gotos dispatching to sixteen
handlers. It checks every generated result against an independent C calculation
and requires an actual successful residency trace. Prior to the cache fix the
direct arm passed and the indirect arm failed the trace; both now pass.

Pinned CPython `Python/ceval.c`, same flags: the first replay emitted 114,082
evaluator bytes and 4,207 actual frame accesses; the corrected native compiler
emits 85,925 bytes and 2,793 accesses, matching the prior optimized evaluator's
exact code and 1,216 relocation records. This is separate from the optional
frontend snapshot improvement. Latest full-runtime and strict-bootstrap results
must come from the corrected replay, not the silently declining one.

**Clean latest checks.** At `7f972a61`, native strict bootstrap verified 56
translation units in each of three stages, all 59 stage-2/stage-3 digests
matched, and all nine compiler smokes passed. Four independent 201-object
CPython executables (stock, snapshot, corrected dynamic allocator, combined)
passed the same 21-module upstream test selection: 1,639 executed and 31
skipped per arm. On this pin the corrected allocator changed executable ELF
sections in exactly `Python/ceval.o` and `Modules/_sre/sre.o`.
The snapshot alone changed executable sections in four TUs; the combined
arm changed five. Comparing all objects to a *different* AIR revision, or
including normally variable compiler include paths in DWARF instead of
examining executable sections, overstates the number of changes.

Across 10 independent C projects and eleven workloads, all 66 reference
comparisons passed (stock/R/RS, O2/O3). R left 19 of 20 executables
byte-identical to latest stock. The exception, O3 Lua, reduced
`luaV_execute` from 28,840 to 20,443 bytes. Eleven randomized same-CPU
trials measured −7.50% cycles (10/11 wins) and −7.66% instructions;
A/A was −0.12% cycles and +0.20% instructions. A separate compiler with
**only the graph-cache correction** produces exactly the same entire Lua
executable as full R and the same executable sections as R for CPython's
`_sre`. It still emits the stock giant evaluator. Attribute the Lua win to
restoring pre-existing allocator eligibility; only the giant evaluator
requires the new dynamic limits.

Three independent same-core sweeps covering all 201 native CPython TUs
(1,809 successful A/AA/R compiles) measured R +0.49% total compile CPU and
+0.79% wall; A/A −0.51% CPU / −0.53% wall. The other 200 TUs were effectively
neutral: −0.56% CPU / +0.03% wall vs A/A −0.59% / −0.61%. In the separate
ceval-only five-rotation PMU gate R took +75.5% CPU and +44.0% peak RSS.
This cost must be considered separately from interpreter execution time.

Eleven shuffled same-CPU rotations of each full CPython executable and a stock
repeat produced the following *median paired* changes. Entries are cycles /
retired instructions versus the stock executable; negative is better.
Every Richards/DeltaBlue/n-body output matched its reference in all 165 runs.

| Workload | Stock repeat (A/A) | Snapshot only | Allocator + cache fix | Both |
|---|---:|---:|---:|---:|
| Richards | +2.91% / +0.00% | −0.42% / −0.89% | −2.12% / −7.41% | −1.05% / −8.30% |
| DeltaBlue | +0.38% / +0.01% | −3.37% / −1.29% | −6.58% / −8.92% | −8.31% / −10.21% |
| n-body | −0.46% / +0.00% | +3.45% / −0.00% | −4.22% / −8.83% | −8.26% / −8.84% |

These latest cycle timings are **contended**, not a quiet-machine forecast.
CPU6 was pinned and the shared timing lock held; per-invocation OS counters
nonetheless recorded median busy time on sibling CPU7 of 37.7%, 46.6%, and
69.5% respectively. The allocator used fewer cycles in 8/11, 9/11, and 7/11
pairs; do not claim a Richards cycle win over its A/A noise. The reductions
in work retired are considerably more consistent than elapsed time. The
original full-program experiment on fb80ff63, above, recorded approximately
98–100% median sibling idle and provides independent evidence on that pin.
Separate Lua and whole-build gates did not log sibling occupancy per run.

### Final regression gate and integration base

Source pin `e745b419` on top of `35adbf4c`: the first full CTest exposed a
cache contract not covered by the focused indirect-dispatch test. Growing the
value-to-block map should preserve loop/frequency facts when every successor
ordinal is unchanged. Before reallocating the slab, check every edge against
the existing graph without writing the undersized map. Retain the derived
facts only after successful replacement with that verified topology. The
existing value-growth assertion is unchanged; a new equal-edge-count case
redirects the latch and proves stale loop facts are not retained.

- Full GCC native CTest: **596 passed, 3 skipped, 0 failed**, 305.95 s.
  Skips: two s390x environment checks and the AIRDB terminal test. JDK was
  deliberately not run. The six-suite native cache test also passed with
  AddressSanitizer and UndefinedBehaviorSanitizer.
- Clean strict bootstrap: 56 native TUs in each of three stages, 59 identical
  stage-2/stage-3 digests, all nine compiler smokes passed.
- Rebuilt all 201 CPython executable TUs for both R and RS on the corrected
  compiler. All 402 objects matched their respective measured versions in
  every executable and allocated section checked; the two linked executables’
  allocated sections also matched (excluding build ID and fileless NOBITS).
  Each binary freshly passed the 21-module CPython selection: 1,639 executed
  and 31 skipped. This is not a full upstream CPython test-suite claim.
- Rebuilt R and RS at O2/O3 across the ten external C projects: all 44
  workload checks matched GCC and all forty candidate executables were
  byte-identical to their benchmarked versions.
- Seven new evaluator-only compile rotations retained the real cost:
  +86.33% compiler cycles, +137.84% instructions, +44.35% peak RSS.
  Observed process CPU was +66.4%, with A/A +8.5%. CPU7 was 63.6% busy at
  median; the sibling was not isolated. A nine-minute, two-second sampling
  window (270 observations) never met the predeclared 3.5% quiescence threshold
  for a whole-runtime rerun. No new quiet-sibling result is claimed.
- Separately checked application to `c2393699`: the three intervening commits
  alter only E2K, s390x and wasm backend sources; no touched paths overlap.
  Git's simulated three-way merge and an independent exact cached patch check
  both succeed. No CTest, self-host, or runtime claim is made for that merge.

Recommendation: the guarded native-AOT allocator is useful for large, sparse
functions where both resource guards and the allocator verifier admit the
program. Full-project compile cost and giant-TU cost are not interchangeable.
Keep the frontend scalar snapshot optional, and do not claim a fix to owner
reloads or the evaluator's extra jumps.
