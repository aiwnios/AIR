# AIR stable merge and scratch-failure regression

The test exercises the actual `AIR_DEFINE_SORT` in `include/air/sort.h`.
The comparator sees only a rank, so two equivalent records can have
different complete keys and payloads. The oracle checks every complete
record in stable order, not just sortedness or a hash of the permutation.

- **Adjacent runs:** all 245,025 pairs of nondecreasing words of length
  0 through 8 over four ranks. A second 232,155 cases repeat each input
  record three times (with separate identities) and select lengths past
  the insertion cutoff. Both the scratch-buffer merge and the actual
  in-place rotation fallback get an independent rank-bucket oracle.
  Guard records bound the array and the shorter scratch span.
- **Public entry point:** 168 cases over size cutoffs, ordered and
  strictly reversed inputs, equivalent records, short-run disorder,
  and mixed natural runs. The macro instantiation counts allocation
  attempts and frees, and returns NULL from every requested allocation
  in the denial arm. That happens in 12 actual heap-scratch cases.
  The output must match an independent sort by (rank, input position).
  This verifies the normal public fallback without changing the shipped header.

Reproduce with `ctest -R '^air_sort(_merge)?$'` in a configured CMake
build, `bazel test //:air_sort_merge_test`, or directly using
`cc -O2 -Wall -Wextra -Werror -Iinclude tests/test_air_sort_merge.c -o air-sort-merge`.
To test the portable node-power branch with GCC/Clang, add
`-U__SIZEOF_INT128__`. For memory/undefined-behavior checks use Clang with
`-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined
-fno-sanitize-recover=all`.

Coverage was observed in both buffered merge directions, both
lower/upper-bound rotation branches, both public allocation sites, and the
transition from preceding disorder into a natural run. A local mutation
that selected the left item on equality during the backwards merge was
caught by the exact record oracle.

This is a bounded test of the C implementation under the stated
strict-weak-order comparator contract, not an unbounded sort proof or a
proof of any production allocator. It does not claim coverage of all
portable targets, invalid comparators, or extreme object sizes.

## Source-derived SMT checks

Run `python3 tests/mc/verify_sort_z3.py` with the `z3-solver` Python
package installed (tested with 4.15.4). A counterexample or solver timeout
fails the run. The obligations check the negation of the claimed property;
`UNSAT` means no counterexample under that obligation's premises.

The SMT models transcribe operations from `include/air/sort.h`; their source
fingerprints require review if one of those C kernels changes. These are not
an automatic translation of C. The proof assumptions are nonempty valid
adjacent runs where required, a strict-weak-order comparator, representable
object/copy sizes, and scratch storage of the required size disjoint from
the input object. For the buffered merge the required scratch capacity is
`min(n1, n2)` elements; for the partition it is the full input length.

- **Powersort:** For adjacent nonempty runs and `2 <= n <= 2^63`, the
  midpoint numerators and the wide branch's scaled intermediates fit.
  The portable step compares before shifting the two equal-bit residues.
  Each step preserves the remaining binary digits of the wide quotient;
  the doubling gap forces a differing digit by bit 63, where the fast
  branch's XOR/CLZ finds it. Separate checks cover the stack push/pop
  indices, the increasing powers, and preservation of an adjacent pair's
  extent when merged. The C boundary test also checks the portable helper
  past the old pre-comparison shift limit (`n = 2^62 + 1`).
- **Branchless partition:** The unrestricted-length step checks both
  stores, including the discarded one, the unread input, the two ordered
  prefixes and the join copy. Bounded replay checks the joined `<=` and
  `>` regions and the strict-`<` peeling pass, including whole-record
  membership and relative order, for every weak ordering at length 1–5.
  The peeling check is conditional on executing that pass, not a proof of
  the recursive caller's heuristics.
- **Buffered merge:** Arbitrary run lengths are used for the non-clobbering
  read/write geometry, exact tail extents and per-source-item consumption.
  The comparison and tie direction select the extremal remaining record by
  `(rank, original position)`. Bounded replay reads and writes the actual
  shared-array layout in both directions, including early exit and tail
  copies, for total length 2–6. It checks sortedness, stability and exact
  permutation of tagged records across every weak ordering.
- **Rotation fallback:** The local checks cover lower/upper-bound search
  updates and progress, the three-reversal mapping, subrange shrinkage and
  the strict cross-run tie boundary. The C harness tests the complete
  recursive fallback; the SMT checks do not prove the recursive algorithm.

The actual-header `tests/mc/verify_sort.c` harness is complementary. For
example, compile and run it alongside `tests/test_air_sort.c` and
`tests/test_air_sort_merge.c` with:

```sh
clang -std=c11 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
  -fno-sanitize-recover=all -Iinclude tests/mc/verify_sort.c -o verify-sort
./verify-sort
```

Repeat with `-U__SIZEOF_INT128__` to force the portable node-power branch
with a compiler that would otherwise choose the wide implementation.
Neither the bounded replays nor the local proofs establish an end-to-end
proof of the public adaptive sort, C pointer provenance/allocator behavior,
performance, or correctness on every target.
