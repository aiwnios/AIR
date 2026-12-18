# TinyCC GNU x86-64 asm oracle
These separately compilable fixtures isolate edge cases exercised by unmodified
TinyCC `tests/tcctest.c` (not a replacement for running that test). Run
`sh check.sh /absolute/path/to/aircc gcc /tmp/new-oracle-output`. The output
directory must not exist. Use an AIR binary configured for GNU Linux x86-64.

GCC 16.2.1 / GNU as on x86-64, GNU11, -O0 and a frame pointer provide the
ordering oracle. Cases 1, 3, 6 and 8 intentionally rely on GCC's placement of
separate volatile asm fragments and register state, rather than claiming that
portable extended asm can omit clobbers across different statements. Testing at
higher optimization levels without accurately declaring clobbers/edges would
not establish any compiler guarantee.

- 1: a numeric label difference spanning forward and backward fragments.
- 2: .data/.previous, ordinary label versus .set, and a symbol reassignment
  whose preceding use must keep the original value.
- 3: RIP-relative address of the current dot and a later alias, near jump to
  the raw EAX consumer.
- 4/5: compiler-described direct memory output, first fixed stack then VLA.
- 6: raw EAX producer and memory-output consumer without a branch.
- 7: unsafe raw stack manipulation in a VLA function, deliberately compile only.
  Neither accepting it nor rejecting it is reported as an execution pass.
- 8: cross-case hidden branches to a single raw EAX consumer.

The reference is rebuilt for every run and must match `expected/` byte for byte.
Failures keep per-case diagnostics. There is no substitute frontend and no
adaptation of TinyCC sources. Real tcctest result and this matrix must be
reported separately.
