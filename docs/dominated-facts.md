# Dominated argument and memory facts

Use `aircc -O3 --air-dominated-facts` (or `-O3-aggressive`) for the experimental
x86-64 SysV C AOT path. The pass requires whole-function register allocation;
`-O2 --air-global-regalloc --air-dominated-facts` requests that combination explicitly. `--no-air-dominated-facts` explicitly disables it.
The last option wins. The default is off, including at the aggressive tier.
The request uses typed feature ID 34. With `-S --air-opt-stats`, successful
trials report folded branches, new field homes, replaced loads and threaded
edges per function. These are counts of AIR edits before code generation.

## Proof and scope

The C adapter runs this trial on small scalar leaves before native scheduling,
liveness and address selection. An admitted dominated-facts plan takes
priority over loop forwarding. Both use a private trial with the original
function as the fallback if cloning, rewriting or code generation fails.

* The existing direct edge simplifier operates on adjacent slot tests.
  Here the initial test may read an argument and a later one may read an
  immutable entry copy. A unique incoming branch arm must dominate the
  later test. Only full-word truth, negation and equality or inequality
  with numeric zero are recognized. A dereference proves nothing.
* Existing GVN requires an available carrier. Sparse MemorySSA forwards
  selected stored values. Here an actual load outside a loop seeds an
  addressless home for repeated dominated loads. The source remains in
  its original block. The field rewrite preserves all stores
  and updates the home after every exact full-word store. Any other store
  must have the same proven base and disjoint bytes, including at wrapping
  displacements. Different parameters may alias. Neither type tags nor
  inferred object boundaries justify skipping a write.
* When two homes are available, a comparison on one incoming path can
  imply a later comparison of those same words. Only explicit jump targets
  change. Skipped blocks must be pure and free of slot writes. Looking
  backward requires a unique predecessor at each step and unchanged homes.
  A shortcut never decides the outcome for the other incoming paths.
  The CFG is rebuilt after each shortcut and the final trial is verified.
* The budget is 64 blocks, 512 input values, 62 input slots, 16 seed
  attempts, two new homes and four shortcuts with at most four hops in
  each direction. Each home needs two static replacements, including
  one in a loop. The trial declines calls, indirect control, assembly,
  atomics, volatile accesses, unclassified effects, returns-twice paths,
  profiling, LTO, debug and unwind maps. The original function remains
  available if trial allocation, validation or code generation fails.

## Verification

Run the `air_dominated_facts` and `air_c23_dominated_facts` CTest targets.
The driver test uses a separately compiled host caller, protected pages,
randomized inputs, explicit veto and no-hit object comparisons. It exercises
offset changes, early exits, overlapping stores, callbacks, pointer
reassignment, differing truth tests, volatile and atomic accesses.

On cJSON revision `c859b25da02955fef659d658b8f324b5cde87be3` the compiler
at `c740ed0d` plus this change folds two tests, replaces seven loads and
threads two edges in `buffer_skip_whitespace`. The non-null, in-bounds,
non-whitespace path in the linked x86-64 binary goes from 31 instructions
and ten data reads to 16 and five. Both offset stores remain visible.
The once-reused content pointer still reloads. A trial with three homes
caused the allocator to reserve a stack frame for the terminal comparison.
These counts describe the generated path. Runtime profitability needs
separate measurement.

### Ordinary O3 explicit request (cb7bfa57 baseline)

On the pinned formatter-free cJSON parse/traverse/free workload, the existing
pass folds two repeated null checks and replaces four loads in
`buffer_skip_whitespace`, reducing the helper from 85 to 68 bytes while
retaining every offset store. The modified `-O3` driver with the flag disabled
produced the exact baseline cJSON object. Seven same-core A/A/B/GCC rotations
(12 iterations each, all identical output, sibling activity at most 4.8%)
gave median B/A cycles -2.88%, instructions -1.31%, branches -2.04%, and
internal elapsed time -2.19%; A/A cycles +0.17% and instructions unchanged.
GCC remains faster. This is a workload-specific result, not a default policy.

Nine upstream translation units (cJSON, SQLite, two Lua units, zlib, xxHash,
LZ4, QOI, minimp3) over three A/A/B rotations gave identical A/A objects;
only cJSON and zlib changed with the option. Weighted retired compile
instructions rose 0.035% median (A/A -0.001%); CPU and wall are within the
noisy A/A variation. Explicit opt-in remains appropriate until more runtime
and cost evidence is available. The driver regression now checks ordinary O3,
O2 with explicit whole-function allocation, veto parity, and a byte read
aliasing the position/limit fields themselves, in addition to the prior
proofs and aggressive-tier tests.
