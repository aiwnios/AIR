# GCC C language compatibility suite

GCC 15.2.0, upstream source commit `5115c7e447fc07457443df874bf57840e8316d5f`.
This harness fetches real GCC tests into **your external cache**, not into the AIR
source tree. Upstream files retain their own licenses. The runner needs Python
3, Git, and a native compiler. No extra Python dependencies.

    python3 tests/c23/gcc_suite.py --fetch --source /tmp/gcc-15.2-suite \
      --cc gcc --phase baseline --report /tmp/gcc-reference.json
    python3 tests/c23/gcc_suite.py --source /tmp/gcc-15.2-suite \
      --cc /absolute/path/to/aircc --phase candidate --report /tmp/gcc-aircc.json
    python3 tests/c23/gcc_suite_test.py

Omit `--fetch` for an existing checkout at the pinned revision. For CI, reuse
the source cache; pass `--jobs 1` for serial runs, or `--match c23-bool` to
limit the test selection. Source bytes used are checked against the Git tree.
The compiler executable runs directly, without fallback to a host compiler.
Each case uses a private temp directory. The reference phase and candidate
phase differ only in metadata and which compiler you supply, not expectations.
Return code 1 means at least one test failed or no test passed. Setup errors
also return nonzero. JSON includes every selected path, flags for attempted
cases, outcome, and failed diagnostic/command output. Never sum skipped tests
or the host reference results into candidate passes.

## Full source tree and broader C audit

`--fetch` downloads the entire pinned upstream `gcc/testsuite` (109,173
tracked files at GCC 15.2.0). Run `--materialize-full` once if an existing
cache was previously sparse. The source checkout stays outside the AIR repo.

```sh
python3 tests/c23/gcc_suite.py --source /tmp/gcc-15.2-suite \
  --materialize-full --scope all-c --cc /absolute/path/to/aircc \
  --phase candidate --jobs 8 --report /tmp/gcc-all-c-aircc.json
```

The `all-c` audit enumerates all C files in `gcc.dg`, `gcc.c-torture`,
`c-c++-common` and `gcc.target`, including auxiliary and architecture-specific
files. It fails if any upstream testsuite file is missing. Top-level
`gcc.dg` cases inherit the upstream compile default; unqualified torture
compile cases run at two optimization levels. Architecture-specific tests,
untranslated DejaGnu directives and unreviewed **execution** cases remain
explicitly skipped. This is a broader compatibility audit, not a complete
DejaGnu run or a claim that every downloaded test was executed.

## Scope of the runner

* The default focused profile discovers top-level `gcc.dg/{c23-,c2x-,gnu23-,gnu2x-}*.c`, and enumerates
  top-level `gcc.c-torture/{compile,execute}/*.c`. This is not a full GCC check.
* Implements unqualified dg-do preprocess, compile (to assembly), assemble
  (to object), link and run. The two flag directives accept only an allowlist.
  The runner skips target selectors, final/scanner directives, unsupported
  regexes, quoted includes needing auxiliaries, multi-TU tests, etc. It does
  not pretend these passed. Line-anchored, literal dg-error/dg-warning
  expectations check file, severity, message and multiplicity. Unmatched
  diagnostics, compiler crashes, timeouts, missing artifacts, and failed
  execution are failures. The harness is stricter than DejaGnu for duplicate
  diagnostics; this is a compatibility signal, not necessarily a language bug.
* Only reviewed, self-contained arithmetic/language programs are executed;
  never bulk-executes historical PR, crash or security reproductions. The
  selected GNU torture cases run at -O0 and -O2 with -std=gnu23 and -w (an
  explicit upstream dialect overrides this where needed). These are **two
  variants**, not two distinct source cases. All other torture paths count
  once as skipped, with a reason. Run on a native host matching the selected
  compiler target: this runner supplies no emulator.
* Includes upstream cases with system headers as written. Results include
  effects of the host C library, compiler-provided headers and linker.
  GCC-specific diagnostics and extensions are a compatibility target; a
  mismatch is not by itself a C23 conformance failure.

Initial reference on x86-64 Linux, GCC 16.2.1 20261122, default selection:
3,983 distinct paths; 184 passing variants, 7 failing variants, 3,802
skipped paths. The 7 failures were extra errors beyond the pinned GCC 15
expectations in attr-deprecated-3, attr-nodiscard-3, attr-reproducible-2,
attr-unsequenced-2, complit-5, concat-1, and gnu23-auto-1. No waivers were
applied. Reference numbers are **not AIR results**.

### First broad audit

Compiler revision `23fda20` and GCC 16.2.1 were run against the same
materialized GCC 15.2.0 tree, using the same planning rules. There were
59,222 distinct C source paths, 54,686 skipped paths, and 6,136 attempted
variants (4,536 distinct source paths). AIR passed 3,395 variants and
failed 2,741; the GCC control passed 5,898 and failed 238. AIR's passing
variants corresponded to 2,327 source paths with no failing variants.

The largest skip buckets were target-specific harness requirements
(34,103), unsupported option groups (7,856), and local include dependencies
(3,194). Work on the harness should teach target selectors and dependency
handling before using this run to assess a percentage of the entire suite.
The GCC control's failures should be triaged separately from AIR failures.

### GNU declaration attribute query

Native `__builtin_has_attribute` returns a boolean integer constant expression;
its type or expression operand is not evaluated. This implementation queries
the attached `reproducible` and `unsequenced` *function type* (not the pointer
object), and the tracked GNU declaration attributes `noinline`, `noipa`,
`always_inline`, `returns_twice`, `used`, `retain`, `weak`, `section`,
`alias`, and `visibility`. String arguments to the last three are exact
matches. Unsupported query names (including `aligned` and `mode`) are diagnosed
rather than treated as absent attributes. This is not the full GCC query
catalog: it does not change `__has_c_attribute` and does not infer optimization
effects from C23 function-type metadata.
