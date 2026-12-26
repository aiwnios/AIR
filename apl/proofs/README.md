# Frontend formalization and validation

Run the readable proof with Rocq (e.g. `rocq compile apl/proofs/Frontend.v`) or Coq 8.20.1 (`coqc apl/proofs/Frontend.v`). It has no project-specific proof library dependencies, uses only the standard library, and prints assumptions for its principal theorems. All 12 printed theorems checked closed under the global context with Coq 8.20.1 / OCaml 5.3.0. No user axioms, admitted statements, or proof holes.

## Correspondence with the implementation

- **Exactly-once effects and right-to-left order:** `eval.c:apl_eval_ref` evaluates right then left and implements assignments/quad effects; `apl_probe_safe` recursively excludes effectful subexpressions, opaque dfns and unknown calls before replay-capable idiom/JIT matching. `air_jit.c:try_eval_bit_stencil_dfn` explicitly rejects system-variable assignments, preserving the specialized local-only planner. The state/trace model proves that the guarded dispatcher agrees with reference evaluation for all ASTs in the modeled language. It abstracts the numeric result away and assumes reads and modeled pure operations are effect-free. It does not prove error-trace or allocator behavior, user dfn recursion, or totality of arbitrary C.
- **Selector domain:** `dag_apply_dyad` rejects dyadic selector aliasing; it cannot represent a selected singleton result using a global domain set by discarded leaves. Normal evaluation is zero-copy and evaluates both operands. Model counterexample demonstrates old rank corruption; all shapes (arbitrary finite lists of natural extents) are preserved by the corrected dispatcher. Nested selector-dependent fusion takes this narrowly scoped fallback, not a global JIT disable.
- **Rank guard:** `parse_rank_spec` requires rank ≤1 and count 1..3. The two specialized paths in `apl_try_eval_jit` check rank ≤1 before matching their count/value patterns. Both modeled specialist predicates imply the reference validity predicate for all natural ranks/counts and integer entries. This is a guard proof, not a full rank operator proof.
- **Tolerant nub:** `apl_idiom_unique` compares each candidate against every earlier input with the same argument orientation as self-index-of, not just retained representatives. `nub_correct_all_lengths` proves prefix-selection equivalence by induction on the list, for any boolean comparison (no transitivity assumption). The nontransitive relative-tolerance witness uses exact integer hundredths; actual floating-point default CT examples are tested in the executable suite.
- **Sorted metadata:** `apl_idiom_adj_order` now separately checks exact adjacent order while computing the tolerant answer; ASC/DSC written only when all exact comparisons also hold over the full owner. Grade/sort/argext require exact order. The proof establishes exact sortedness in both directions for every list in the modeled numeric order. It does not verify flag invalidation or memory safety of all array views.
- **Adjacent run mask/starts:** in the F64 paths of `apl_idiom_run_mask` and `apl_idiom_run_starts`, update previous element on every iteration, not only after an unequal pair. The list induction verifies equivalence to the pairwise comparison of neighboring inputs. Same nontransitive default CT chain is included in execution tests.

The executable regressions pass in reference, optimized and strict modes via `test_air_apl apl/tests/frontend_semantics.apltest`; the Python CLI trace regression compares exact stdout and exit status in three modes. CMake registers both new tests. The proof is a semantic specification/model tied to specific source decisions and cross-checked by these executable witnesses. It is not a verified C-to-Rocq translation, proof of all APL primitives, validation of all floating-point operations, or proof of native codegen. Native floating-point overflow/promotion and backend-specific issues are proved/tested separately.

The pre-fix independent validation milestone on b8c0b483 used 22 SMT queries and 317 differential expressions across frontend and backend topics. The corrected frontend passes all 308 frontend-only expressions from that corpus plus 30 adjacent-run cases (338 expressions, 1,014 executions; zero discrepancies), all 637 stock and 40 new three-mode conformance cases, and 5 exact CLI traces in three modes. No backend-only claim is made by this source patch.

# Backend formalization and combined gate

Run `rocq compile apl/proofs/Backend.v` (or `coqc apl/proofs/Backend.v`). The
23 checked principal obligations cover the power-of-two mask and exact loop
partition; aligned lane/byte bounds and checked count recurrence; a conditional
signed rank-1 reverse bound; checked signed I64 intervals and magnitude; and
checked fusion rules for intermediate nonfinite/promotion visibility. The
finite-magnitude theorems use an explicit binary64 rounding contract and valid
leaf metadata as assumptions; they do not prove the floating-point library,
allocator, all stride/view forms, instruction encoding, or arbitrary C.

The executable regressions in `apl/tests/apl_stress.apltest` cover masked
BIGF-producing add/sub/multiply, comparisons at default and zero tolerance,
rank/reduce/scan/compress, disabled-bignum errors, scalar/vector-tail agreement
and the minimum signed integer endpoint. Numeric fusion retains ordinary
vectorized kernels when the checked guard admits them, and falls back when a
possibly masked intermediate cannot be proved finite. Explicit `--fast`
retains its documented relaxed behavior. A magnitude scan can incur an
additional pass for affected DAGs; this is a correctness change, not a
verified speedup or a benchmark claim.

Combined verification on exact base `b8c0b483` with both source patches:
Coq 8.20.1 checked all 35 principal theorem assumptions closed under the global
context. Independent GCC build of the 25 core AIR sources and APL CLI/test
binary passed 696 conformance cases in three evaluator modes (637 existing,
19 numeric and 40 frontend additions), 5 effect traces in three modes, and
338 frontend bounded expressions in all three modes without discrepancies.
These are source-mapped proofs and concrete implementation checks, not a
whole-compiler proof. For independent Rocq reruns, build in a temporary
directory or remove generated `.vo`/`.glob` files afterward.

### Cached F64 magnitude guard

The guard stores a positive owner-wide exponent in the F64 arm of the
`AplBuf` range union, with a separate `APL_FL_F64_BOUND` tag; integer
`range_known` remains untouched. It occupies the original 48-byte header
on the LP64 test host. Positive facts cover all views; a partial-view
scan cannot publish an owner bound, and failed (NaN/Inf) scans are never
cached. Allocation, slab reuse, and `apl_copy_at` invalidate the tag;
published raw payloads must not be modified without invalidation. The
runtime is single-threaded with non-atomic buffer refcounts.

The contiguous scan takes the maximum IEEE binary64 biased exponent
(safe upper bound, potentially loose at exactly one). The existing
finite output check can simultaneously establish a bound. Producers
derive bounds only when input metadata or scalar loads suffice; no
additional bulk scan is introduced for a plain map. Arithmetic guards
and the fallback on potentially hidden overflow remain intact.
`Backend.v` adds four proof obligations for bound restriction, clone,
invalidation and exponent arithmetic. These model the stated ownership
and IEEE representation assumptions, not C pointer safety or codegen.

Measured before the subsequent typed SIMD SSA merge, using GCC -O3
on the same common AIR library at b8c0b483, cloud EPYC 9V74 CPU 4.
Eight balanced four-arm trials per workload (stock, original Rocq fixes,
identical-fixes A/A, cached fixes), 672 observations over 21 cells. All
checksums and displayed output hashes matched. Runtime medians:

| Default workload | Stock | Original fixes | Cached fixes |
|---|---:|---:|---:|
| Dot product (100k F64) | 18.1 µs | 127.1 µs | 18.1 µs |
| Squared L2 (100k F64) | 18.8 µs | 128.3 µs | 18.8 µs |
| OLS + R² (50k F64) | 36.9 µs | 203.7 µs | 39.8 µs |
| Matmul (64×64) | 52.9 µs | 57.0 µs | 51.9 µs |
| Hidden add/compare (100k F64) | 188.4 µs | 245.4 µs | 191.0 µs |

Official twelve-workload geomean of paired ratios: -38.15% vs original
fixes, -2.85% vs stock. Strict-mode six-workload geomean +0.88% vs stock;
OLS retains a small overhead. These are finite workloads and do not
establish speed on arbitrary data or targets. Full regression tests
separately cover hidden exceptional results and buffer mutation.
