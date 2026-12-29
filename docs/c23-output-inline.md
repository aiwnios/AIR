# Inlining private helpers with a common output

The original experiment was off by default. The native O3 policy now uses the guarded version after the quiet-core gate; O2 remains off unless `AIR_C23_OUTPUT_INLINE=1`. Set `AIR_C23_OUTPUT_INLINE=0` to veto the policy. Original code and tests are in
`1020c7e19a022caccd44613357e102cd78f72d78`. On AIR `9e2d4cb1fe7ae82ef4a469ea44b5a92430f5cf02`
one SQLite call accounted for the only admission in 160 native O2 translation
units. The extended index workload retired 2.93% fewer instructions. Its
search function grew by 797 bytes and elapsed time was inconclusive.

## Where the opportunity occurs

The C emitter can inline source expressions before the module exists.
`prepare_cir_for_air` then runs readonly data folding, two rounds at most
of private argument agreement, bounded constant cloning, the CIR inliner,
SROA and x87 lowering. In `emit_verified_air`, `cir_callee_effects_build`
summarizes rewritten internal functions before each function's scoped
promotion. Its acyclic readonly proof sets memory and frame facts on private
direct calls. A helper that stores through an output parameter cannot get
that fact. AIR's compact leaf recipes in `block_inline.h` and `link_index.h`
are a separate path. Native C lowering does not retain every promoted
callee as a template for subsequent callers.

Local FTLC 0.4.23 source at `7e83658721a3a8f8b9e15603f3093cfc84bf8e0a`
uses write summaries to select a second LICM opportunity, then inlining,
constant argument propagation and later no-capture analysis
(`src/ir/pipeline.cpp`, lines 1094–1125). Its `src/ir/inline.cpp` also
plans small guarded paths. The local Asgard release symbol listing
(build `a3f5cf331bc555841c6a749a9d7c933085849a05`) contains
`opt_effect_summaries`, `opt_ipcp_return_fact`, `opt_ipcp_clone` and
`opt_inline_promoted_loop_calls_fast`. Symbols alone give no pass order or
performance attribution. AIR can use its existing private call index before
promotion and leave the normal downstream passes in charge of storage.

## Selection and safety

The experiment consumes original private sites once at the end of
`cir_specialize_module`. A rewritten clone name, incompatible signature,
ISA mismatch, escaped or interposable definition, no-inline restriction,
unwind/debug, PGO, kernel, LTO or file assembly rules out the corresponding
rewrite. The native switch is compiled into `cir_air.c` only. It adds no
serialized metadata and runs no extra scheduling or allocation pass.

* Require positive estimated caller loop depth and a direct, full local
  read immediately after the call. Depth is the existing backward-edge
  heuristic. Neither test establishes an alias fact.
* Match a bounded ladder of tests with straight-line exits. Allow integer
  and pointer operations, ordinary loads, private scalar homes and one
  store to the same output parameter on every exit. Reject escaping
  callee homes, opaque operations, volatile and atomic accesses, further
  calls and aggregate ABI operations.
* Copy every path using the existing scalar CFG splice. Preserve stores,
  loads, parameter evaluation, return values and the original definition.
  Place the blocks next to the call site using existing jump compaction.
  No readonly tag or local escape bit is strengthened.
* Limit the callee to 31 blocks, 512 instructions, 512 as the next-ID
  bound and eight small locals. Keep the existing 256-block and
  4096-instruction caller checks. Screen at most 512 sites and splice at
  most two per TU, one per caller. Discard that caller's stale site index.

## Reproduction

```sh
cmake -S . -B build-output -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAIR_BUILD_C23=ON -DAIR_BUILD_TESTS=ON -DAIR_EXPERIMENTAL_C_OUTPUT_INLINE=ON
cmake --build build-output --target aircc -j2
ctest --test-dir build-output --output-on-failure -R 'air_c23_(output_inline|private_specialize|inline_constant_dispatch|native_volatile|x64_ipra)$'
```

For an O3 control, use `AIR_C23_OUTPUT_INLINE=0` with the same compiler,
or set `-DAIR_EXPERIMENTAL_C_OUTPUT_INLINE=OFF` in a separate build.
For the historical O2 trial below, set `AIR_C23_OUTPUT_INLINE=1` for the
candidate; the unmodified O2 default is the control.
Use the SQLite amalgamation with SHA-256
`6c35bc5f7f85eac9c49928bacbb02bb694b547aabf69197e058cca245ad80e83`.
Compile it and `tests/c23/realbuild/project_smoke/bench.c` separately with
`-O2 -std=gnu11 -D_GNU_SOURCE -DB_SQLITE -DSQLITE_THREADSAFE=0
-DSQLITE_OMIT_LOAD_EXTENSION` and the amalgamation include directory.
Set `AIR_OUTPUT_INLINE_TRACE=1` for admissions and `AIR_OPT_REPORT` to an
empty file for code sizes and spill counts. Link with the host compiler
and `-lm -ldl`. Check stdout against GCC before measuring with
`perf stat -e instructions:u,branches:u`.

## Evidence

A reduced index workload sampled with `perf record -e instructions:u`
put 12.9% of samples in `sqlite3BtreeTableMoveto` and 3.9% in
`sqlite3GetVarint`. The latter writes the decoded integer through a
pointer. The loop discards its length result, then reads the local.
The call passed the new test at estimated depth three with nine exits
and 496 instructions. The caller grew from 1274 to 2071 bytes. It still
reported zero spills. The SQLite TU retained 2463 reported spill slots.

| SQLite workload | Stock instructions | Enabled instructions | Change |
| --- | ---: | ---: | ---: |
| 3 scan | 3,138,651,138 | 3,113,467,553 | −0.80% |
| 128 index | 2,793,502,736 | 2,750,109,364 | −1.55% |
| 1024 index | 5,753,986,756 | 5,585,532,320 | −2.93% |

In a second workload, insert sequential integer primary keys starting
at 1, 128, 16384, 2^21, 2^28, 2^40, 2^42, 2^49 and −50001. Use 125,
12345 and then 50000 rows respectively. Run 80000 prepared lookups per
case, with row offset `(i * 2654435761u) % rows` in 32-bit unsigned
arithmetic. Each fetched value must equal offset modulo 101. Including
setup, retired instruction changes were −0.18%, −0.71%, −2.37%, −3.08%,
−3.42%, −4.24%, −6.35%, −6.81% and −9.16%. All matched GCC.

Rejected alternatives included copying just the first one, two or three
early returns and replaying the original call on the remaining path.
The first two grew 1024-index instructions by 2.18% and 3.51%. Three
cut them by 2.16% but four-byte rowids increased work by 6.05%. The
full ladder without adjacent placement saved 2.57% on 1024 index.
An additional output-slot reclassification with signedness conversions
saved 18 code bytes and had negligible instruction benefit.

| Corpus | TUs | Sites screened | Changed objects |
| --- | ---: | ---: | ---: |
| AIR | 55 | 2100 | 0 |
| Git | 40 | 506 | 0 |
| CPython | 16 | 677 | 0 |
| SQLite | 2 | 512 | 1 |
| Lua | 33 | 98 | 0 |
| zlib | 12 | 14 | 0 |
| xxHash | 2 | 0 | 0 |

The 159 other objects were byte-identical in a fresh paired build.
Git and CPython used mixed host links with AIR-built units. Git diff
and revision counts, Python compilation of two library modules, and
the four project smoke benchmarks matched references. The compiler
linked from the 55 AIR objects reproduced six reference objects.
These checks cover a subset of self-hosting.

## Timing limits

Randomized A/A and A/B triples used CPU12 under
`/tmp/air-bench-timing.lock`. CPU13 was 83.6% busy during compilation
and 84.7% busy during runtime. The compilation sample was the first TU
of each of the seven groups, three repetitions, with all 63 output
hashes checked. Median changes in summed CPU and wall time were
+4.20% and +4.51% for A/A and −5.82% and −5.56% for A/B. Across a
separate eight-TU instruction-count sample, compiler work changed
−0.012% for A/A and +0.015% for A/B.

| Runtime, five paired repetitions | A/A CPU | A/B CPU | A/A wall | A/B wall |
| --- | ---: | ---: | ---: | ---: |
| Scan | +2.07% | −1.65% | +2.31% | −0.72% |
| Index 128 | +3.82% | −3.93% | +3.97% | −5.20% |
| Index 1024 | −0.89% | +0.43% | −1.02% | +2.34% |
| Four-byte keys | +11.96% | −1.75% | +12.21% | −3.10% |
| Negative keys | −2.45% | −4.51% | −2.17% | −5.31% |

The timing data do not establish an improvement. Keep the experiment
off pending quiet, layout-controlled measurements and broader admission
evidence. The single hit also argues for comparing a profile-directed
budget before expanding the screen.


## Local evidence

The original worktree keeps the local scripts and receipts under
`build-ipa/`. The paired corpus manifest is
`~/workspace/air-bench/runs/ssa-gvn-dc4fba3c/manifest.json`, with paths
remapped by `run.py` and all 160 source hashes checked against
`ssa-use-prune-9e2d/units-sha256.json`. Both arms used the pinned
`cir_air.c` input and included files. Use `compare.py` on `a.log` and
`e.log` for the actual comparison. Their individual `change` fields
refer to an older archive with two different AIR objects.

The Release builds reuse existing host objects from the local
`ra-codegen-ffc7/build` archive. Recompiling the original
`cir_air.c` and relinking reproduced the reference compiler byte for
byte. The disabled build also reproduced that binary. The experimental
CMake compile recipe produced the same binary as the measured arm.
The SHA-256 digests are recorded below.

| Build | SHA-256 |
| --- | --- |
| Control and disabled | `13ff30840bbaf2214f42524e688a9516ff587b6d8ee621409788a7a62338aff8` |
| Enabled | `70e72e758cb92f93b449f5ebb7eafca44c97a7535e0ef11c5f2b70415e9c696f` |

`ctest.log` covers the five focused tests. `e-oracles.log` contains
the project checks. `initial.jsonl`, `keys.jsonl`, `c-sql.jsonl` and
`d-sql.jsonl` cover rejected variants. `e-sql.jsonl` and `e-key.jsonl`
record the selected variant's PMU counts. The rowid harness is `key.c`.
`compile.jsonl`, `build-counts.jsonl` and `e-time.jsonl` separate compile
timings, compiler instruction counts and application timings.
