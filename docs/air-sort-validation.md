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
