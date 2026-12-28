# C23 frontend: where the time goes

This experiment targets the native C frontend. It does not change the backend,
move work from preprocessing into parsing, train on any source tree, or write a
persistent header/token cache. The reference is AIR `8c8ff12e`; `f602cd64`
was the starting point before a separate assembler change landed.

## What was measured

The Git 2.48.1 and CPython 3.15.3 source pins are in
[`sources.json`](../bench/projects/large_apps/sources.json). These are *compile*
times: 40 Git and 16 CPython translation units, chosen by baseline syntax-check
CPU among the larger files. The samples are not a full-project build time.
Program builds and output oracles are separate correctness gates. GCC 14.2
libiberty is a third, much smaller-TU workload, not a build of the GCC compiler.

Each arm compiles the same preselected sources in a freshly started process
per TU, one TU at a time, with the same headers, preprocessor definitions,
language mode and `SOURCE_DATE_EPOCH`. Compile wall time includes driver
startup, child programs, and kernel time; CPU is child user+system. Warm OS
page cache is allowed; compiler-generated persistent caches are not. Reserve a
physical core, leave its SMT sibling idle, and alternate the order of the
candidate, reference and a second label for the *same* reference executable.
Compare within a run: power/frequency changes can more than double
absolute compile times. Five rounds are appropriate for differences of several
percent; sub-percent changes within A/A variation are not conclusive.

To replay from a configured native source tree and a verbose GCC build log:

```sh
python3 bench/projects/c23_frontend/sample.py --project git \
  --source "$GIT_SOURCE" --make-log "$GIT_GCC_VERBOSE_LOG" --cpu 12 \
  --headers "$BUILD/air-c23-include" --rounds 5 --verify \
  --cc "main=$MAIN/aircc" --cc "linked=$LINKED/aircc" \
  --cc "spans=$SPANS/aircc" --cc "control=$MAIN/aircc"
```

Use `--project cpython` and its source/log pair for CPython. Preserve the
generated upstream headers. `units.json` fixes membership and order; missing
recorded flags, a failed compilation or a difference in normalized `-E -P`
text (no stripping of whitespace) or emitted object bytes fails the check.
`-E` includes the cost of output serialization; `-fsyntax-only` skips that
serialization and includes parser and semantic checks. Do not estimate parser
cost by subtracting externally timed `-E` from externally timed syntax-only.

## Why ordinary C files are expensive

A source-file read is not a translation unit. Baseline instrumentation counted
13,656 source visits / 69.9 MB for Git and 7,626 / 98.5 MB for CPython across
these samples. Read/close/input NUL checks cost just 57 and 44 ms *in total*
on warm data. The two representative TUs had zero major faults. This does
not measure cold disk, and does not mean opens or directory enumeration cost
nothing. It explains why replacing read() or buying a faster disk is not the
first fix.

The source is lexed into location-bearing tokens, macro candidates are looked up,
and complex substitutions must be rescanned in the current environment.
Before the span change, Git allocated 1.39 million individual intermediate
preprocessing tokens plus 1.42 million array slots; CPython allocated 6.81
million individual plus 2.04 million array slots. Git ran 162,938 replacement
expansions; CPython ran 511,340. 962,827 / 1,552,755 tokens respectively were
copied back out of direct lexical output after a fast-path rejection. Git
flattened 1.31 million tokens; CPython 3.04 million. Distinct hot profiles:
Git setup.c spent roughly 17% of sampled cycles in the line lexer, 7% in
preprocessing dispatch and 4.5% in type specifiers; CPython pylifecycle.c
spent roughly 11% in the line lexer and about 18% across macro replacement,
expansion and output flushing. These per-TU profiles are not averages over
all source trees.

## Implementations and tradeoffs

* **Linked control, `bafb4c7c`.** Store a macro's immutable definition and
  its replacement operations in one allocation. Reuse an occupied arena for
  synthetic predefined lines; cut builtin dispatch and avoid repeatedly
  materializing declaration-attribute state on ordinary unannotated types.
  On the initial five-round rebased sweep, Git CPU medians for PP, syntax,
  O0 and O2 changed from 0.66/0.80/1.25/1.61 seconds to
  0.63/0.74/1.19/1.54. CPython changed from 0.89/1.07/1.69/2.08 to
  0.83/0.98/1.59/1.99. Paired syntax reductions were 7.14% and 7.64%;
  total O2 reductions were 3.58% and 4.76%. Both syntax A/A controls were
  within 0.1%.
* **Contiguous tokens, `bafe34b6` and `e6556758`.** Raw macro arguments,
  substituted bodies, conditional expression tokens, paste/stringify inputs,
  feature probes and assembler paths all use spans. Ordinary token records
  have no next pointer. A single sentinel at the end of each immutable
  rescan span carries the continuation into its caller, including function
  names that acquire their opening parenthesis from a different buffer.
  The arena retains old storage after growth, so an outstanding cursor never
  points into a reallocating array. Raw argument slices are borrowed only
  while contiguous; conversion of a line comment or a span crossing needs
  a private copy. Top-level C output writes final tokens straight into the
  parser's buffer. Nested prescans retain their disabled-name information.
  The immutable hide-set cons lists, condition stack and allocation block
  lists are unrelated to the removed *token* linked list and remain.
* Replacing a linked representation need not immediately make it faster:
  linked output could transfer ownership with a pointer; a growing span can
  require a copy, and a sentinel must be processed at a rescan boundary.
  The initial list-free checkpoint retired 4–7% more instructions than the
  improved linked control on the representative samples. Cursor and slab
  effects must be compared to that control, not only to older main.

## Negative trials

Pinned MIT rapidhash V3Nano (`bc4b4baa48a15ff52ff4725e1ccdcda62815221c`)
was compared with the current private identifier hash and FNV-1a. Across
836,570 measured spelling spans (38,520 unique), mean nanoseconds per key
were 8.27 FNV, 5.00 current, 5.46 Rapid. At the sampled load average probe
lengths were 1.327, 1.405 and 1.326. Constructed similar identifiers exposed a
real weakness in the current index hash (36.63 mean probes vs 2.13 Rapid),
but whole-corpus compile timing did not support changing the default here.
Never replace the FNV values used by other consumers just because an isolated
microbenchmark prefers a different hash. Hash equality still requires spelling
equality, and the portable fallbacks and identifier hashes remain unchanged.

A persistent raw lex archive was investigated separately and explicitly
excluded. It is not part of this patch or any number in the table above.
Stack argument scratch, smaller token records, delayed span terminators,
alternate scan order and raw-pending representations did not independently
establish a worthwhile win. An ordinal-token shortcut failed semantic parity
and was rejected outright.

### Finishing the rescan conversion

A first conversion preserved GCC/Clang results but still modeled argument
prescans as temporary builders. Five reserved-core rounds confirmed that
`e6556758` made Git/CPython preprocessing **1.78%/4.08% slower than the
linked control**, despite being faster than the upstream starting point.

`8476ab7b` addresses that cost without relying on headers seen on an
earlier compile:

1. Compile each definition's replacement operations and validate complex
   operators at definition time. Simple literal/argument programs require
   neither stringification nor token pasting. Complex bodies, reserved
   variadic spellings, and `%:`/`%:%:` still run the original checks.
2. On invocation, evaluate referenced arguments once, in first-use order;
   an unused argument is never expanded. Borrow a bounded argument when
   prescan is proven to be the identity (including disabled names, source
   validation, target state, conditional operators and recursion depth).
3. Reserve the actual result extent, then write substitutions directly into
   the rescan span. Consume empty placemarkers without losing their spacing.
   Apply expansion coordinates, system-header status and disabled-name sets
   as before. Join to the caller only after the output is complete. A macro
   name produced on either side of that boundary is still eligible for rescan.

An additional lexical filter made an ordinary corpus byte-identical but
**failed** an existing `-std=c17 -pedantic-errors` check: `(__extension__`
on the preceding line must suppress the extension diagnostic from `#embed`.
Skipping preprocessing on that line prematurely emitted the token. This
shortcut was removed entirely. Reducing the substitution workload is
independent of this failed lexical shortcut.

### Where the time goes after the rewrite

A separate instrumented executable measured CPU **inside** `fe_pp` (includes
lexing) and `fe_parse` (includes semantic processing). These are medians of
three rotated rounds on CPU 10, not the reserved-CPU-12 uninstrumented driver
measurements below. Every arm produced the same token count in every TU.

| Corpus | Tokens passed to parser | Main PP / parse (s) | Linked PP / parse (s) | List-free PP / parse (s) |
|---|---:|---:|---:|---:|
| Git, 40 TUs | 3,465,182 | 1.261 / 0.782 | 1.168 / 0.700 | 1.211 / 0.707 |
| CPython, 16 TUs | 4,517,972 | 1.844 / 0.940 | 1.694 / 0.860 | 1.705 / 0.859 |

Lexing plus preprocessing still consumes roughly three fifths to two thirds
of the combined PP/parse CPU. The rewrite preserves the parser's gains; its
remaining cost relative to the improved linked control is in preprocessing,
particularly on Git. These inclusive phase measurements are **not** a
claim that file reads take that much time. There is no separate syscall
charge or compiler runtime improvement baked into this comparison.

The nested-expression oracle is independently replayable (replace these
paths with the two compiler binaries):

```sh
python3 bench/projects/c23_frontend/rescan_oracle.py \
  --baseline /path/to/old/aircc --candidate /path/to/new/aircc \
  --host gcc --host clang
```

## Final matched results on Chopped

Compiler code `8476ab7b91e2`, upstream `8c8ff12e`, improved linked control `bafb4c7c`. Ryzen 7 7745HX, pinned CPU 12; CPU 13 was kept free. Five rotated rounds, four arms, uninstrumented release build, fresh compiler invocation per TU. These host clocks were lower than in the initial sweep above. Absolute values between sweeps should not be compared. Deltas are paired medians; the CPU/wall columns are absolute medians.

### Git, 40 TUs

| Pass | Main CPU / wall (s) | Linked CPU / wall (s) | List-free CPU / wall (s) | CPU vs main | CPU vs linked | Linked A/A CPU |
|---|---:|---:|---:|---:|---:|---:|
| Preprocess | 1.800 / 1.827 | 1.707 / 1.735 | 1.733 / 1.761 | -3.77% | +1.63% | -0.20% |
| Syntax only | 2.169 / 2.197 | 1.994 / 2.022 | 2.022 / 2.049 | -6.57% | +1.38% | +0.09% |
| O0 object | 3.408 / 3.435 | 3.240 / 3.268 | 3.285 / 3.313 | -3.94% | +1.02% | +0.03% |
| O2 object | 4.455 / 4.483 | 4.293 / 4.320 | 4.300 / 4.328 | -3.32% | +0.17% | -0.72% |

Syntax-only / O2 CPU: 48.7% upstream, 46.4% linked, 47.0% list-free.

### CPython, 16 TUs

| Pass | Main CPU / wall (s) | Linked CPU / wall (s) | List-free CPU / wall (s) | CPU vs main | CPU vs linked | Linked A/A CPU |
|---|---:|---:|---:|---:|---:|---:|
| Preprocess | 2.365 / 2.377 | 2.219 / 2.232 | 2.217 / 2.228 | -6.45% | -0.21% | -0.30% |
| Syntax only | 2.849 / 2.861 | 2.624 / 2.637 | 2.625 / 2.637 | -7.90% | +0.03% | +0.27% |
| O0 object | 4.566 / 4.580 | 4.299 / 4.313 | 4.297 / 4.311 | -5.86% | +0.09% | +0.12% |
| O2 object | 5.684 / 5.696 | 5.429 / 5.442 | 5.402 / 5.415 | -4.96% | -0.67% | -0.54% |

Syntax-only / O2 CPU: 50.1% upstream, 48.3% linked, 48.6% list-free.

### GCC 14.2 libiberty, 65 TUs

Three rotated rounds; upstream A/A. One further TU (`sha1.c`) used an unavailable x86 intrinsics header; both compilers rejected it identically and it was excluded from timing. This is not a timing for the GCC compiler as a whole.

| Pass | Main CPU / wall (s) | List-free CPU / wall (s) | CPU vs main | A/A CPU |
|---|---:|---:|---:|---:|
| pp | 0.816 / 0.882 | 0.790 / 0.855 | -3.21% | +0.23% |
| syntax | 0.870 / 0.908 | 0.831 / 0.869 | -4.40% | +0.26% |
| o2 | 1.245 / 1.291 | 1.202 / 1.248 | -3.30% | +0.57% |

### Correctness and limits

* All nine frontend, C23 language, scope, lexical, preprocessing, macro-shape and conformance suites passed. Strict native self-host compiled 56 TUs per stage, including the native driver; all 59 stage-2/3 digests matched.
* Git and CPython: 56 exact preprocessed-text and 56 exact O2-object pairs. GCC libiberty: 130 successful comparisons plus two identical negative outcomes as noted above.
* Full builds: Git v2.48.1 matched reference revision traversal, diff, single-thread pack bytes and strict fsck on a generated 24-commit repository. CPython 3.15.3 matched reference dictionary and graph smoke outputs. These were real full builds; runtime oracles are correctness checks, not throughput claims.
* Cross-checks: 17 rescan sizes through 8,193 tokens (34 GCC/Clang streams), four exact invalid-source diagnostics, 36 definition checks including 19 rejections, and 12 executable checks. The generated rescan suite exercised 3,120 nested expressions, 48 exact baseline outputs and 48 host-compiler token streams. The span-boundary and generated suites also ran with ASan+UBSan on the lexer, preprocessor and frontend allocation code, using the system allocator so ASan can interpose.
* The twofold frontend speed target and 20% share were not reached. Removing the intermediate token list does not remove lexical analysis, header parsing, ordinary declarations, external driver cost, or full rescans under changed macro environments. No persistent token cache or training was used.

### Short-spelling and interner trials

Each cell is the median paired CPU / wall change against the linked frontend. Two independent three-round rotated matrices on CPU 12; each includes an identical linked A/A control. These are exploratory variants, not the compiler measured above.

| Corpus | Pass | Bounded equality, 2–16 bytes | Bounded + smaller PP token | A/A |
|---|---|---:|---:|---:|
| Git | PP | +0.97% / +0.95% | +1.29% / +1.25% | +0.08% / +0.09% |
| Git | syntax | +0.90% / +0.87% | +1.28% / +1.27% | +0.02% / +0.00% |
| CPython | PP | -1.32% / -1.31% | -0.75% / -0.75% | +0.09% / +0.08% |
| CPython | syntax | -0.88% / -0.87% | -0.41% / -0.40% | +0.41% / +0.38% |

| Corpus | Pass | Bounded + 16K initial slots | Bounded + 8K slots, half load, skip re-probes | A/A |
|---|---|---:|---:|---:|
| Git | PP | +0.08% / +0.10% | +0.88% / +0.86% | +0.32% / +0.33% |
| Git | syntax | -0.48% / -0.52% | -0.04% / -0.03% | -0.16% / -0.16% |
| CPython | PP | -1.53% / -1.50% | -1.80% / -1.80% | +0.03% / +0.04% |
| CPython | syntax | -0.95% / -0.93% | -1.74% / -1.72% | -0.26% / -0.26% |

The bounded comparison uses overlapping 2-, 4- or 8-byte head/tail reads, never reads outside the spelling, and still checks all bytes. Initial table size and load changed only the private index. The skip-probe prototype skips only occupied slots already ruled out by the lexer and resets the skip after a resize. The packed-origin experiment stores a valid static sentinel in place of a separate source-token boolean, not in pointer alignment bits. None changes externally visible FNV values. Each timed experimental binary was first required to match the same 112 preprocessed-text/object comparisons.

The 8476ab7b code additionally passed 26 semantic, reflection, VLA, constant-expression, declaration, scratch and harness suites (35 selected suites total). On the standalone `setup.c` / `pylifecycle.c` samples, final frontend user-cycle profiles attributed 18.0% / 11.5% to the central lexer and 4.9% / 20.3% to expansion; the two workloads should not be treated as interchangeable.

### Peak memory

On five rotated syntax-only invocations per arm (GNU time maximum RSS, KiB;
these are individual TUs, not an entire project), the list-free compiler used
123,172 KiB on CPython `pylifecycle.c` versus 129,208 linked and 127,232 main.
That is **5.9 MiB less than linked, 4.7%**. The second linked control was
129,264 KiB. Git `setup.c` showed no such win: 22,740 KiB list-free, 22,692
linked, 22,696 main. A tiny stdin declaration was about 10 MiB on every arm.
A real memory saving on one macro-heavy TU does not establish a compilation
speedup on a different program.

**Decision at this checkpoint:** keep the measured 8476ab7b rewrite experimental,
rather than promoting a known Git PP regression over the linked frontend. The
16K initial index plus bounded spelling comparison is the only follow-up here
that closed the Git PP gap within the A/A control while reducing CPython PP and
syntax CPU. Three rounds are a screening result, not enough to promote it.

## Follow-up: bounded spelling matches and interner sizing

This separately tested compiler uses the list-free preprocessor plus short, bounded spelling comparisons and a 16K initial index. It does **not** change the hash function or remove exact spelling comparison. The former 2K index starts at 32 KiB on LP64, the new one at 256 KiB. That reservation is not a measured RSS increase of 224 KiB per compile.

### Git, 40 TUs

Five paired rounds on core 12. CPU and wall in seconds.

| Pass | Main CPU / wall | Linked CPU / wall | List-free + intern CPU / wall | CPU vs main | CPU vs linked | Linked A/A CPU |
|---|---:|---:|---:|---:|---:|---:|
| PP | 1.796 / 1.823 | 1.713 / 1.740 | 1.707 / 1.734 | -4.99% | -0.31% | -0.36% |
| Syntax only | 2.147 / 2.175 | 1.994 / 2.022 | 1.983 / 2.011 | -7.65% | -0.42% | -0.14% |
| O0 object | 3.420 / 3.449 | 3.241 / 3.268 | 3.230 / 3.258 | -5.66% | -0.24% | +0.15% |
| O2 object | 4.457 / 4.485 | 4.292 / 4.320 | 4.272 / 4.300 | -4.19% | -0.47% | -0.31% |

Syntax-only / O2 CPU: upstream 48.2%, linked 46.5%, candidate 46.4%.

### CPython, 16 TUs

Five paired rounds on core 12. CPU and wall in seconds.

| Pass | Main CPU / wall | Linked CPU / wall | List-free + intern CPU / wall | CPU vs main | CPU vs linked | Linked A/A CPU |
|---|---:|---:|---:|---:|---:|---:|
| PP | 2.363 / 2.375 | 2.213 / 2.229 | 2.178 / 2.190 | -7.85% | -1.41% | -0.05% |
| Syntax only | 2.846 / 2.859 | 2.610 / 2.623 | 2.587 / 2.600 | -8.93% | -0.78% | +0.25% |
| O0 object | 4.556 / 4.570 | 4.306 / 4.321 | 4.267 / 4.280 | -6.36% | -0.79% | +0.04% |
| O2 object | 5.671 / 5.685 | 5.411 / 5.425 | 5.373 / 5.388 | -5.40% | -0.63% | -0.26% |

Syntax-only / O2 CPU: upstream 50.2%, linked 48.2%, candidate 48.2%.

### Smaller translation units

GCC 14.2 libiberty, 65 TUs, three paired rounds. As before, the unsupported 66th TU was not included in timing.

| Pass | Main CPU / wall (s) | Candidate CPU / wall (s) | CPU vs main | A/A CPU |
|---|---:|---:|---:|---:|
| pp | 0.815 / 0.880 | 0.766 / 0.830 | -6.09% | +0.15% |
| syntax | 0.869 / 0.907 | 0.811 / 0.848 | -7.16% | -0.14% |
| o2 | 1.240 / 1.284 | 1.166 / 1.210 | -6.12% | +0.19% |

A separate 5 × 48 fresh-invocation test used a three-line TU with no includes. Median CPU per invocation (ms): bafb 2.612, verified 2.525, shortfinal 2.532, bb 2.616. Here `verified` is the pre-interner list-free binary and `bb` is the identical linked control. Do not extrapolate heavy-TU savings to an empty compiler launch.

### Exact candidate gates

* Tested source `4dee4a1f`. All 35 selected C23/preprocessing/semantic suites passed; strict bootstrap compiled 56 TUs/stage, with all 59 stage-2/3 digests equal.
* Another 112/112 comparisons with line markers enabled (plain `-E` and comment-preserving `-E -C`) were identical in stdout, stderr and return status on all 56 Git/CPython TUs.
* Exact normalized PP and O2 objects: all 112 Git/CPython comparisons; 130 successful libiberty comparisons plus two identical baseline diagnostics. The full Git and CPython builds and their runtime oracles passed with this compiler.
* All 3,120 generated nested preprocessor expressions, 17 boundary cases, 36 grammar/definition checks, and 12 executable checks passed. The span, rescan, and macro-shape suites passed with ASan+UBSan. Additional invariants included five previously colliding private-index pairs and every single-character mismatch position in names of length 2–32. A separate Linux guard-page harness checked 132,600 equal/mismatch cases at both edges of accessible pages, for lengths 2–256.
* No persistent cache/training step; target of a twofold reduction or a 20% frontend share is still unmet.

**Integration recommendation:** use the list-free candidate if removing linked
macro-token sequences is the goal. The earlier 1.63% Git preprocessing
regression against the improved linked control did not reproduce here: the
candidate now took 0.31% less CPU, within the 0.36% A/A variation. Treat that
as parity, not a Git preprocessor speedup. CPython preprocessing and syntax
used less CPU in all five pairs versus linked, by medians of 1.41% and 0.78%.
Full O2 compile CPU changes versus official main were −4.19% for Git, −5.40%
for CPython, and −6.12% for the GCC libiberty subset. These are compiler
throughput results, not generated-program speedups.

Three independent process maximum-RSS trials on the exact candidate (GNU
time, median KiB): Git `setup.c` 23,300 vs 22,724 linked, CPython
`pylifecycle.c` 123,544 vs 129,296 linked, tiny stdin declaration 10,472 vs
10,248 linked. The larger initial table is not free on every workload.
The standalone Linux guard-page fixture is in
`bench/projects/c23_frontend/identifier_guard.c`; its header includes the
replay command. No persistent cache, trained artifact or special compiler
invocation was used.
