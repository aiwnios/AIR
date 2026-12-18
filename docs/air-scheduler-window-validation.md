# Scheduler operand windows and wide calls

The scheduler tests compare legal IR against the same DAG before scheduling.
Durable instruction labels reconstruct the original permutation, and an
independent reference evaluation compares each conditional-select output,
including values not returned by the function.

- **Actual scheduler windows:** 144 deterministic comparisons, with
  top-down FAST and bidirectional FULL across the 64-value Apter and
  65-value CSR boundary. Dense 173- and 174-value inputs give 510 and 513 operand entries
  in `SchedWinOps`, respectively, bracketing its 512-entry inline array.
  Inputs extend to the full 256-value window. The test checks the scheduler
  selected the expected representation, exact operand remapping and exit
  value, and each record of the permutation against five input triples.
- **Split-window remapping:** 64 more differential comparisons cover
  nonzero block bases, FAST (128-value) and hot FULL (256-value) first
  windows, and 0–3-value tails that the scheduler leaves in their original
  order. Tails of 4, 63, 64, and 65 values exercise both scheduler
  representations. Cross-window uses and the return value must refer to
  the same original values after remapping. Four input triples exercise
  every result, whether or not a legal schedule actually reorders a case.
- **Actual call boundary:** 48 C variadic payload values with duplicates,
  a late producer, a live value needed after the call, and a dynamic
  SysV vector-register count (AL). FAST and FULL keep the call outside the
  exactly 64- or 65-value producer window. The x86-64 JIT result is checked
  against an independent unsigned checksum for eight inputs on each arm.
- **Wide collector component:** independent storage and unique-order
  oracle over 90 call/window pairs (4,534 packed entries). Distinct in-
  window operand counts bracket 32 and grow beyond 128. It checks earlier
  cached rows after allocation growth and verifies duplicate arguments
  and out-of-window operands are handled correctly. This standalone test
  passes *valid* call IR to the collector in isolation. Real calls are
  scheduling barriers and never enter a reorderable production window
  as wide-arity instructions.
  The component also packs the full local ordinal range (0–255). Five
  forced failures exercise the 32/64/128-entry operand buffer and
  512/1024-byte packed cache growth paths: failure must be reported,
  and a fresh attempt must preserve the correct prefix and cached rows.

Run the scheduler regressions with:

```sh
ctest --test-dir build -R '^air_sched(_fuzz|_operands)?$' --output-on-failure
cc -O2 -Iinclude tests/mc/verify_sched_operands.c -o verify-sched-operands
./verify-sched-operands
```

The component includes the implementation directly, so do not link in
another copy of `sched.c`. For Clang ASan/UBSan use
`-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined
-fno-sanitize-recover=all`. In the production test build also use
`-fno-sanitize=function`: native JIT functions have no Clang function
metadata before their entry addresses. The sanitizer build instruments
the scheduler/test host code, not generated machine code.

At the tested revision, coverage recorded 64 real CSR inline-to-heap
grows in the unit test. The component also exercises further heap
growth. This is bounded normal-program differential coverage, not an
unbounded proof or a sanitizer claim about the generated machine code.
