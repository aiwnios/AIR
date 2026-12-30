# AIRcc on real C projects

This is the original December 19, 2026 ten-project/eleven-workload AIRcc comparison, with a reusable runner. The workload C/Lua source and argument counts are unchanged. `SOURCES.tsv` pins the same upstream revisions. The original experiment used AIR `98944177850aae452d36741881a0131d58d35a01`; this runner deliberately accepts any externally built AIRcc executable so later compiler revisions can be compared. TinyCC is a comparator, not a timed project; libdeflate was retrieved but not measured in that experiment, so it is excluded here.

## Setup

Requires Linux x86-64, Python 3 (standard library only), Git, GCC, Clang and GNU binutils (`size`). GCC is always required to provide the matched oracle and common final linker. AIRcc must be an existing native compiler build. TCC is required only if selected; the pinned checkout can be built using GCC. Preparing the SQLite amalgamation and TCC locally requires GNU make, Tcl (SQLite), and the corresponding upstream build dependencies.

From the AIR repository root, prepare external sources in a new directory **outside** the repository:

```sh
python3 bench/projects/prepare.py --source-root /path/to/benchmark-sources \
  --with-tcc --build-support --jobs 2
```

This explicit preparation command fetches each official upstream commit in `SOURCES.tsv`, checks its exact Git ID and tracked cleanliness, generates `sqlite3.c`/`sqlite3.h` and builds TinyCC plus `libtcc1.a` when requested. Nothing is installed system-wide. Existing checkouts are inspected, not updated or overwritten. Use repeated `--project` options to fetch a subset, omit `--with-tcc` if not needed, or use `--verify-only` to inspect existing clones without modification. For the MP3 workload the same pinned upstream codec test bitstream `minimp3/vectors/l3-test45.bit` must be available locally; it is used only for decoding and checksumming, not playback or redistribution. No third-party sources, test data, executables, toolchains, or benchmark results belong in AIR.

## Run

Quick correctness smoke using all four comparators on cJSON:

```sh
python3 bench/projects/run.py --source-root /path/to/benchmark-sources \
  --aircc /path/to/aircc --project cjson --check-only \
  --out /tmp/air-project-smoke
```

The full original workload matrix (one compile observation, eight runtime rounds, first four with GCC A/A pairs) is the default when no selections are provided:

```sh
python3 bench/projects/run.py --source-root /path/to/benchmark-sources \
  --aircc /path/to/aircc --out /tmp/air-project-timing --cpu 2
```

`--cpu` is optional (replace 2 by an available CPU); all timed builds and runtime processes use that affinity when supplied. Run measurements serially on an idle host and keep its SMT sibling idle where possible. `--out` must be new; results are never appended to an old run.

Select any union of project and specific workload names, repeatable optimization levels and compilers:

```sh
python3 bench/projects/run.py --source-root /path/to/benchmark-sources \
  --aircc /path/to/aircc --out /tmp/air-project-o3 \
  --project xxhash --workload sqlite-index \
  --compiler aircc --compiler gcc --compiler clang --level 2 --level 3 \
  --compile-rounds 3 --rounds 8 --warmups 1
```

`--project sqlite` selects both SQLite workloads; `--workload sqlite-index` selects only the indexed workload. GCC is included as the oracle even if not selected explicitly. `--aircc`, `--gcc`, `--clang` and `--tcc` select executable paths; TinyCC defaults to `source-root/tcc/tcc` and uses the paired pinned `-B` directory and `libtcc1.a` support archive. `--native` adds `-march=native` to AIRcc/GCC/Clang, and is incompatible with TCC (no equivalent native tier). The baseline comparison is not native-tuned and has no LTO. Repeat `--flag=-f...` for extra common compile flags, `--aircc-flag=...`, `--gcc-flag=...`, `--clang-flag=...`, `--tcc-flag=...` for compiler-specific flags, and `--link-flag=...` for extra common link options. These may alter comparability; the exact flags are recorded. Defaults preserve the original GNU11 `-O2 -D_GNU_SOURCE`, with `-ffp-contract=off` on GCC/Clang only. TCC's `-O2` is not equivalent to GCC/Clang's optimization level.

`--check-only` compiles, links and runs one correctness probe per arm (and an independent GCC reference), but skips timed rounds. Compile/link observations are still recorded; they are smoke artifacts, not reliable performance measurements when other work is active. `--compile-rounds` repeats object build and link with stable seeded compiler order, default one, explicitly a single observation. `--rounds`, `--aa-rounds`, `--warmups`, `--build-timeout` and `--runtime-timeout` are adjustable. Default warmups are zero *additional* runs: the original correctness check itself warms each arm. The default build and runtime timeouts are 240 and 45 seconds.

## Original workload definitions

| Workload | Project | Original workload |
| --- | --- | --- |
| `lz4` | LZ4 | Compress and decompress 16 MiB deterministic mixed data ×2 |
| `xxhash` | xxHash | Dependent-seed scalar XXH3, 96 MiB input ×8 |
| `zlib` | zlib | Level 6 compression/decompression, same 16 MiB ×1 |
| `kissfft` | KISS FFT | 8192-sample complex FFT ×1400 |
| `qoi` | QOI | Encode/decode 1600×1000 RGBA ×8 |
| `stb` | stb | Resize 1920×1080 RGBA to 930×523 ×4 |
| `minimp3` | minimp3 | Decode `l3-test45.bit` ×10, frame count and PCM digest |
| `cjson` | cJSON | Parse/traverse/free same 32,000-element array ×6 |
| `lua` | Lua | Lookups/callback sorting of 30,000 records ×10 |
| `sqlite-scan` | SQLite | Aggregate by full scan of 200,000 in-memory rows ×7 |
| `sqlite-index` | SQLite | Same in-memory database, 1024-row indexed ranges ×800 |

Project source selection, macros, and arguments match the original experiment. Lua's original source glob is represented by its root-level tracked `.c` list excluding `ltests`/`onelua`, equal to the original 33 TUs at the pin; stray untracked `.c` files cannot enter the new build. XXH3 is the portable scalar upstream source path in every compiler (`XXH_VECTOR=0`, undefine `__SSE2__` and `__SIZEOF_INT128__`), not necessarily scalar machine instructions after compiler optimization. minimp3 uses `MINIMP3_NO_SIMD` on every arm. SQLite uses `SQLITE_THREADSAFE=0` and `SQLITE_OMIT_LOAD_EXTENSION`. SQLite setup, deterministic data construction, and Lua input creation are outside the workload timers. cJSON generates the same original document using literal copies and unsigned decimal digits rather than per-row libc `sprintf`, so whole-process hardware-counter profiles no longer include formatted input construction. The timed parse/traverse/free sequence and repetitions are unchanged; numeric parsing still legitimately uses the upstream library's `strtod`. Project implementations are unmodified. No test corpus source is copied from upstream into the repository.

## Measurement and results

Each translation unit records separate compile wall time and child user/system CPU using `getrusage(RUSAGE_CHILDREN)` where available. Compile time includes process startup, preprocessing, code generation and assembler, not linking. Build totals sum translation units; failed partial builds are labeled, not treated as speed results. Final link uses GCC with the same system libraries and target object files for every arm (plus pinned TinyCC's support archive for TCC), with wall/CPU measured separately. Only the final requested build round is run; earlier successful binaries are not reused if the final build fails. The text size is GNU `size` text bytes. Repeated builds record source/object hashes and timing for every TU; medians use successful complete observations only, annotating their count. A single compile round is not enough for reliable fine performance comparisons.

Runtime is the original internal `BENCH` clock (monotonic elapsed except Lua `os.clock`, process CPU); an additional external process wall/child CPU measurement is recorded separately and includes setup. Every timed result must match GCC of the same selected optimization level (exact checksum/output except floating-point KISS FFT, relative tolerance `2e-6`). This is workload-level comparison, not a full upstream test suite or proof. Compiler order in timed rounds uses the original deterministic shuffle seed; the first four rounds include GCC A/A pairs by default. Invalid runs are retained with diagnostics but excluded from speed summaries, and the script exits nonzero if any selected build/check/run fails. Runtime comparisons use medians of within-round ratios only for complete matching arms; the equal-weight geometric mean is computed only across all selected successful workloads of an optimization tier. Ratios above 1 are slower. Examine A/A noise and workload-specific numbers before interpreting a change.

`results.json` contains exact pins, source/tool/object/executable hashes, generated support artifact hashes, workload selection, all compile/TU/link metrics, oracle checks, warmups, raw runtime/A/A runs, per-workload and compile summaries, and complete-suite geomeans. `commands.json` contains exact invocations; per-build logs and intermediates appear under the requested output directory. The terminal prints compile tables, correctness decisions, and runtime summaries. No CSV or checked-in result artifacts are used. Retain the output directory separately if sharing evidence.

## Additional optional real-project benchmarks

These runners preserve the original default 11-workload matrix. They pin upstream sources and use project-provided drivers where available; supplementary deterministic correctness workloads are documented separately.

- [LMDB, PCRE2, libxml2](memory_libs/README.md): `memory_libs/run.py`, including upstream `mtest`/`mdb_stat`, `pcre2test`, and `xmllint` tools.
- [Git, Valkey, CPython](large_apps/README.md): `large_apps/driver.py`, including Git's `t/perf`, `valkey-benchmark`, and pinned pyperformance workloads.
- [History replay](large_apps/README.md#history-replay): run Git, PCRE2, CPython and Valkey on the same changelog and check every intermediate result.
- Box2D v3.0.0: see the native SIMDe and upstream benchmark options below.

Prepare or build each independently, or use the unified `bench/projects/suite.py` entrypoint to list, prepare, build, and run any combination of all 17 pinned projects (`core`, `box2d`, `memory_libs`, `large_apps`) while still delegating to each suite's authoritative runner:

```sh
python3 -B bench/projects/suite.py list
python3 -B bench/projects/suite.py prepare --source-root /tmp/air-bench-src \
    --suite all --with-upstream --build-support --jobs 2
python3 -B bench/projects/suite.py run --source-root /tmp/air-bench-src \
    --out /tmp/air-bench-out --aircc "$PWD/bazel-bin/aircc" \
    --suite all --mode smoke --opt O2 --upstream
```

Use `--project cpython --project box2d ...` or `--suite large_apps` to select a subset, `--mode build-only` to compile without running workloads, `--mode full --rounds 5 --cpu N` for full timing measurements, and `--dry-run` to inspect the exact command plan. No benchmark runs automatically or changes the default `run.py` suite.

## Optional: Box2D 3.0.0 with bundled SIMDe

This separate Linux x86-64 runner does not change the default 11-workload matrix.
Box2D v3.0.0 (MIT) vendors SIMDe 0.8.0 (MIT; git tree
`8570e3c1c237057bb0299d835a5f0366a166075b`). Later Box2D releases no
longer contain this dependency. Fetch only the pinned upstream project:

```sh
python3 bench/projects/prepare.py --source-root /tmp/air-projects --project box2d
python3 bench/projects/box2d.py --source-root /tmp/air-projects --out /tmp/box2d-O2 \
  --cc "$PWD/build/aircc" --cc clang --opt O2 --isa avx2 --rounds 5
```

GCC is the mandatory reference; `--gcc` sets its path. Omit `--cc` for GCC
alone. Repeat with a **new output directory** for `--opt O3`. One logical CPU
is chosen from the available affinity mask, or set `--cpu N`. AVX2 requires a
capable host. `--isa sse2` uses SIMDe's emulated eight-float solver. `--isa
nonative` also disables native SIMDe dispatch, but is **not a scalar engine**:
compiler vector extensions and autovectorization may remain. No identical
scalar-only switch exists in this release. In the non-native mode only, every
compiler gets `-include stdatomic.h`: this old SIMDe snapshot references
`atomic_thread_fence(memory_order_seq_cst)` on its C11 fallback path without
including the standard header. Native AVX2/SSE2 commands do not change.

All 35 tracked engine C files must compile with the selected compiler; the
runner keeps first diagnostics per TU and never substitutes GCC-built engine
objects. Every arm reuses fixed GCC-built drivers and unchanged upstream
release scene setup, with GCC as final linker. No graphics, enkiTS, upstream
launcher or C++ code is needed. This is a separate benchmark harness, **not**
the upstream benchmark executable or unit suite.

LargePyramid, ManyPyramids and JointGrid each run on one worker, at 1/60 s,
four substeps, one warmup, eight measured steps. Their oracles check final
move-event transform float bits and world counts. The fourth workload performs
65,536 seeded broadphase overlap queries on ManyPyramids and checks all
per-query hit counts. Every timed run must match the recorded reference exactly;
also inspect the mandatory GCC reference. Harness timings exclude world creation
and warmup; RSS is process high-water KiB, not incremental solver allocation.
Results include raw paired GCC A/A samples, compiler executable and object
digests, compiler commands, individual TU CPU/wall/RSS, engine .text size,
wall/CPU per step or query and engine allocation counters. Failed or partial
builds have no executable or timing estimate. Keep output external to both
checkouts; toolchain compatibility failures are useful results.

### Build Box2D's own benchmark (do not run it yet)

```sh
python3 bench/projects/prepare.py --source-root /tmp/air-projects --project box2d --project enkits
python3 bench/projects/box2d.py --source-root /tmp/air-projects --out /tmp/box2d-official \
    --upstream-benchmark --build-only --cc "$PWD/build/aircc" --opt O2 --isa avx2
```

This optional path builds Box2D's actual `benchmark/main.c` and all five original
release scenes (JointGrid, LargePyramid, ManyPyramids, Smash and Tumbler).
The selected C compiler builds **all 35 engine C files and all six launcher/scene
C files**. Only enkiTS's two C++ scheduler files and the final link use the host
C++ compiler (`--cxx`, default G++). The scheduler is pinned to
`c947c2c4acfc1af535a28ab0bc9af0081242305c` instead of fetching a moving
branch. On Linux the stock v3.0.0 launcher literally says `(int)return sysconf`;
the build verifies that exact occurrence and swaps the tokens to
`return (int)sysconf` in a **generated copy only**. Source hashes for both
files and the archive/driver are recorded. No pristine checkout is edited.

`--build-only` skips the supplementary timing harness. The upstream executable
is **never run automatically**, even if `--upstream-benchmark` is set. Use the
printed `cd … && ./box2d-upstream-benchmark -t=1` command later; the original
program writes its CSV files in its working directory. Do **not** invoke it
with `-h` as a dry run: this release prints help and then proceeds into the
benchmarks. Its own timings/counters are distinct from the supplemental fixed
oracle workloads above; building or printing its path is not a timing result.

### Optional cJSON exact-integer conversion

The stock `cjson` workload still calls the host libc's `strtod`. To measure
compiler-generated conversion on the **same JSON bytes**, select both arms:

```sh
python3 bench/projects/run.py --source-root /path/to/benchmark-sources \
  --project cjson --cjson-integer-strtod --aircc /path/to/aircc \
  --compiler aircc --compiler gcc --compiler clang --compiler tcc \
  --level 2 --level 3 --out /tmp/cjson-comparison
python3 bench/projects/test_cjson_integer_strtod.py /tmp/cjson-comparison --locale ro_RO.utf8
```

`--workload cjson-integer-strtod` requests just the experiment. The unified
`suite.py run` accepts `--cjson-integer-strtod` alongside `--project cjson`.
Only the variant compiles the pinned cJSON translation unit with
`-Dstrtod=cjson_bench_integer_strtod`. **Each compiler builds its own shim**
at the same settings as its cJSON object; other code still calls libc normally.
The variant accepts complete ASCII decimal integers with optional sign and
magnitude at most 2^53. These are exactly representable in binary64 under any
rounding mode, including signed zero. For a suffix, locale separator, exponent,
larger magnitude, non-digit or other unproved case it calls libc on the original
input; it is not a general replacement for libc.

Both arms still parse/traverse/delete 32,000 records six times. The variant's
BENCH time includes numeric conversion, just as stock does; process timings
add startup, corpus creation and final output. Variant records, source/object
hashes and ratios use their own workload identity and are excluded from the stock
geomean. Report the experiment separately from unmodified upstream performance.
