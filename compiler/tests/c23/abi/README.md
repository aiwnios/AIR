# C23 / x86-64 System V cross-compiler ABI

Each row compiles two independent translation units, links their objects using the reference compiler, and checks their actual result. One TU is built by the candidate, one by GCC or Clang, then the roles are reversed. There is no LTO and no candidate fallback. This tests interoperation, not just whether a compiler agrees with itself.

From this directory:

    ./run.py --candidate gcc
    ./run.py --candidate clang
    ./run.py --candidate /absolute/build/aircc --json=abi-results.json

Use repeated `--ref` to select reference compilers, repeated `--cflag` for candidate options, and repeated `--ldarg` for explicit runtime libraries. All compilers must support `-std=c23`. All 40 rows are intended to pass. Unsupported features, unavailable toolchains, link errors, wrong results, signals, and timeouts are failures, not skips or expected-pass results. JSON records which stage failed and its diagnostic. Compile and link stages have 30-second per-command timeouts.

| Case | What crosses the object boundary |
|---|---|
| mixed-sse-int-struct | Two-eightbyte struct in separate SSE/integer register classes, both directions |
| hidden-sret | 24-byte return via hidden result pointer, by-value memory arguments |
| variadic-register-overflow | Named GP argument, alternating promoted integer/double varargs past both register limits |
| stack-arguments | Eight integers and ten doubles; GP and SSE register pools independently exhausted |
| narrow-arguments-return | Signed 8-bit and unsigned 16-bit integers and a boolean |
| indirect-callback | Reference-defined callback entered from candidate or vice versa, including FP return |
| tls-cross-tu | One shared thread-local address and mutations observed from either object (not a multithreading test) |
| bitint67 | C23 unsigned 67-bit argument and return with high bits |
| long-double | x87 return retaining precision beyond binary64 |
| union-and-sse-pair | Integer-class union, plus struct occupying two SSE eightbytes |

Target: x86-64 Linux, default SysV LP64, default floating-point mode. These focused native fixtures complement upstream tests; passing them does not establish full ABI or C23 conformance.

### Additional scalar call boundary tests

Add `--call-cases` to the same commands to run a separate 48-row matrix:
nine integers through an indirect call; six or nine named GP arguments to a
variadic callee; nine named SSE arguments; and interleaved GP/SSE arguments
overflowing both register banks; and named floats plus a promoted unnamed float
with a hidden result pointer and exhausted SSE registers. Two mixed-aggregate
cases exhaust just one register class: SysV must put the whole aggregate on
the stack, leaving the other register available for the trailing scalar. The cases check the actual named arguments,
unnamed register and stack arguments, and va_copy state. Four variadic
aggregate cases check whole-stack placement with one spare GPR, one spare
XMM, or a mixed INTEGER/SSE argument with either register bank exhausted.
Trailing scalars check that the spare register remains available and that the
stack cursor advances past the aggregate. They leave the
original 40-row matrix unchanged.

Use `python3 bench-calls.py --candidate /path/to/aircc` for the separate
native timing fixture. Execute the following related mixed-TU fixtures
independently; they are qualification gates and may expose current gaps:

    AIRCC=/absolute/build/aircc python3 test_memory.py
    AIRCC=/absolute/build/aircc python3 test_register_pair.py

The first checks MEMORY-class aggregates and the hidden result pointer.
The second exercises mixed INTEGER/SSE result pairs across indirect calls.
