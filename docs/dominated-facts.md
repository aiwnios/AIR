# Dominated argument and memory facts

Use `aircc -O3-aggressive --air-dominated-facts` for the experimental
x86-64 SysV C AOT path. `--no-air-dominated-facts` explicitly disables it.
The last option wins. The default is off, including at the aggressive tier.
The request uses typed feature ID 34. With `-S --air-opt-stats`, successful
trials report folded branches, new field homes, replaced loads and threaded
edges per function. These are counts of AIR edits before code generation.

## Proof and scope

The C adapter runs this trial on small scalar leaves before native scheduling,
liveness and address selection. It shares the existing loop-cache trial and
failure fallback. When both experiments are requested, an admitted loop-cache
plan has priority. The separate loop-forward trial retains its fallback role.
No feature implicitly activates either of those experiments.

* The existing direct edge simplifier operates on adjacent slot tests.
  Here the initial test may read an argument and a later one may read an
  immutable entry copy. A unique incoming branch arm must dominate the
  later test. Only full-word truth, negation and equality or inequality
  with numeric zero are recognized. A dereference proves nothing.
* Existing GVN requires an available carrier. Sparse MemorySSA forwards
  selected stored values. Here an actual load outside a loop seeds an
  addressless home for repeated dominated loads. The source remains in
  its original block. The loop-cache materializer preserves all stores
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
