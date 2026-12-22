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
build, `bazel test //compiler:air_sort_merge_test`, or directly using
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

## Removed Z3 transcription

An earlier `tests/mc/verify_sort_z3.py` restated selected `sort.h` kernels in
Python/Z3. It was bound to the header only by SHA-256 digests of source spans,
so it proved properties of the transcription, not of `sort.h`: refreshing a
digest after a header change let a wrong node-power implementation pass Z3
while `tests/mc/verify_sort.c` failed. The script and its invocation are
removed. No SMT model of the sort remains, and none should be described as a
proof of the implementation.

The actual-header `tests/mc/verify_sort.c` harness is the sort verification.
Compile and run it alongside `tests/test_air_sort.c` and
`tests/test_air_sort_merge.c` with:

```sh
clang -std=c11 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
  -fno-sanitize-recover=all -Iinclude tests/mc/verify_sort.c -o verify-sort
./verify-sort
```

Repeat with `-U__SIZEOF_INT128__` to force the portable node-power branch
with a compiler that would otherwise choose the wide implementation;
`scripts/verify-models.sh` and CTest run both configurations.
This bounded harness does not establish an end-to-end proof of the public
adaptive sort, C pointer provenance/allocator behavior, performance, or
correctness on every target.
