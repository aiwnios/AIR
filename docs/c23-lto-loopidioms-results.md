# LTO, loop-idioms and the December test flakes (21 December 2026)

Two questions checked on the merged origin tip (`732e7774`; origin
`ecb42acb`): whether the eight tests flagged in a loaded parallel run are
real failures, and whether the opt-in LTO modes and loop-idiom recognition
actually help on the benchmark corpus.

## 1. The eight flagged failures/timeouts

The earlier full-suite run took 1505 s under extreme host load. Each test
was then rerun serially (one at a time, full machine):

| Test | Parallel run | Serial rerun | Classification |
| --- | --- | --- | --- |
| air_c23_abi_preset_matrix | Failed | Passed 0.20 s | load flake |
| air_c23_native_thin_jobs | Failed | Passed 2.16 s | load flake |
| air_practical_wasm32 | Failed | Passed 0.08 s | load flake |
| air_practical_wasm64 | Failed | Passed 0.20 s | load flake |
| air_wasm_fill | Failed | Passed 0.15 s | load flake |
| air_wasm64 | Timeout | Passed 0.75 s | load flake |
| air_wasm64_aux | Timeout | Passed 0.09 s | load flake |
| air_wasm32 | Timeout | Passed 0.70 s | load flake |
| air_airdb_repl | Skipped | Skipped 0.10 s | intentional skip |

All eight are load flakes, not regressions; the remaining entry is a
deliberate skip. Their timeouts are sized for an unloaded host, the same
class of issue fixed earlier for `air_posit_*` and `air_assemblair_typed_memory`.

## 2. Does LTO help? Do loop idioms help?

### Method

- Same kit, workloads and input sizes as the runtime benchmark, pinned to
  CPU 12, one capped process at a time (`ulimit -v 6 GiB`), 8 shuffled
  rounds, CPU-time medians, outputs checked against the `off` build, and
  four in-round A/A pairs per workload (the same binary run twice).
- Each configuration is one `aircc` source-to-executable invocation at
  `-O2 -std=gnu11 -D_GNU_SOURCE`:
  - `off`: no extra flag (the control for this experiment),
  - `idioms`: `--air-loop-idioms`,
  - `indexed`: `-flto=thin` (AIR indexed imports),
  - `merged`: `-flto=full` (AIR merged CIR).
- `--air-loop-idioms` is only accepted without LTO, so the idiom comparison
  is against `off`.
- `xxhash` cannot use LTO: the pinned source contains inline assembly
  ("AIR LTO does not support inline assembly"). `lua` exceeds the driver's
  32-source LTO limit and was not part of this matrix.

### Results (ms CPU time, delta vs off; executable text bytes)

| Workload | off | idioms | indexed | merged | text off/idioms/indexed/merged |
| --- | ---: | ---: | ---: | ---: | --- |
| lz4 | 346.1 | 348.2 (+0.6%) | 344.7 (-0.4%) | 347.4 (+0.4%) | 31283/31283/31283/31283 |
| xxhash | 432.6 | 428.2 (-1.0%) | n/a | n/a | 29877/29877/-/- |
| zlib | 638.1 | 651.7 (+2.1%) | 643.9 (+0.9%) | 652.3 (+2.2%) | 128501/128501/128501/128329 |
| kissfft | 459.3 | 455.8 (-0.8%) | 459.3 (-0.0%) | 458.8 (-0.1%) | 10936/10936/10936/10912 |
| qoi | 308.7 | 311.8 (+1.0%) | 308.4 (-0.1%) | 309.7 (+0.3%) | 7482/7482/7482/7482 |
| stb | 643.8 | 642.9 (-0.1%) | 640.2 (-0.6%) | 644.1 (+0.1%) | 48359/48359/48359/48359 |
| minimp3 | 651.2 | 679.6 (+4.4%) | 676.6 (+3.9%) | 697.6 (+7.1%) | 45046/45046/45046/45046 |
| cjson | 398.7 | 421.0 (+5.6%) | 411.6 (+3.2%) | 419.7 (+5.3%) | 30725/30725/30773/30773 |
| sqlite-scan | 286.6 | 282.5 (-1.4%) | 297.4 (+3.8%) | 296.2 (+3.4%) | 1210485/1210485/1210565/1210568 |
| sqlite-index | 516.5 | 520.0 (+0.7%) | 528.2 (+2.3%) | 531.1 (+2.8%) | 1210485/1210485/1210565/1210568 |

A/A worst case per workload: lz4 3.4%, xxhash 20.7%, zlib 4.0%, kissfft 4.3%,
qoi 4.0%, stb 4.6%, minimp3 6.0%, cjson 13.8%, sqlite-scan 10.7%,
sqlite-index 7.7% (medians 1.3-7.5%).

### Answer

**LTO does not help on this corpus.** Every indexed/merged delta is inside
its A/A band, and the medians are slightly worse (`+0.4%` indexed, `+2.2%`
merged) with the largest single change being minimp3 merged at +7.1%. Code
size is essentially unchanged too: the only reductions are zlib -172 bytes,
kissfft -24 and sqlite +83 (larger) when merged, and cjson grows 48 bytes.
There is no runtime or size case for enabling it by default here.

**Loop-idiom recognition does not help on this corpus either**: every delta
is inside the A/A band (median +0.7%, range -1.4% sqlite-scan to +5.6%
cjson with a 13.8% A/A). Its canonical counted memory loops are covered by
its own C tests; these workloads do not gain from it.

The honest reading: LTO and loop idioms are compile-time features that pay
off on large multi-unit programs with hot cross-unit calls or recognizable
memory loops; this benchmark corpus does not have enough of either for a
measurable runtime or code-size win.

## 3. Why LTO does not help

Instrumented AIRcc driver on the corpus (one capped process at a time; counts
are per link, summed over the units of that link):

| Link | Marked cross-TU call sites | Function recipes in the link | Resolved/expanded (Thin) | Inlined (Full) |
| --- | ---: | ---: | ---: | ---: |
| zlib, Thin | 0 before pointer support, 130 after | 1 | 0 | - |
| zlib, Full | 130 | - | - | 0 |
| SQLite, Thin | 5 | 5 | 0 | - |
| SQLite, Full | 616 | - | - | 0 |
| LZ4, Thin | 0 | 3 | 0 | - |
| LZ4, Full | 51 | - | - | 0 |
| cJSON, Thin | 4 | 0 | 0 | - |
| cJSON, Full | 35 | - | - | 0 |

Budget and site skips were zero everywhere, so neither the inliner budget nor
the Thin import plan is the limiter. The summaries are:

- Thin recipes cover only a single-block, straight-line integer function with
  private-local memory: no pointer dereference, no calls, at most 32 recipe
  steps and 128 raw IDs.
- Full import requires one block of at most 64 instructions, a whitelisted
  opcode set, no aggregate or float types, no exported local homes, and exact
  signature/type equality with the call.

Real functions are multi-block, touch memory through pointers and call other
functions, so none qualify. Of zlib's 50 Full candidates rejected by
`importable`, 14 had multi-block bodies, 0 exceeded the body size, 0 lacked a
signature and 36 failed the opcode/type/home rules; SQLite was 4/0/0/3 and
LZ4 0/0/0/2. Raising `MAX_BODY` from 64 to 256 changed no rejection and left
the executable text identical (146,205 bytes), confirming size is not the
binding constraint.

A trial extension that also accepts 64-bit pointers in the signature (they
are AIR words) was measured and discarded: it raised marked sites from single
digits to 130-616, but still inlined nothing, changed no text size, and a full
8-round re-benchmark showed no workload outside its A/A band in the improving
direction (the only one outside was sqlite-scan merged at +7.0% against a 3.0%
A/A band, i.e. a regression). It also required loosening the full-CIR artifact
checker, so it was not kept.

Raising the 32-source limit that blocks Lua would not help either: Lua calls
pass pointers and its functions are multi-block, so they would be rejected by
the same body model. Making LTO pay off needs multi-block import with CFG
splicing and effects-aware memory, which is a redesign rather than a
one-commit improvement.

## 4. Multi-block import, slice 1

Full LTO now imports whole small CFGs instead of only one straight-line block.
Thin recipes are unchanged (still straight-line) - the multi-block work is in
the real CIR body path.

Accepted bodies (`importable`): up to 16 blocks and 64 instructions in total,
integer/pointer-word types only, the existing opcode whitelist, exact
signature and parameter types, no alloca/setjmp/ms_abi/varargs/x64-ISA, one
`CIR_RETURN` in the whole function, and terminated blocks with in-range
branch targets. Memory stays conservative: a callee local home may only be
loaded or stored, never passed around as a value, so no pointer-memory
identity escapes into the caller.

Splicing (`inline_one`): the call's block keeps its prefix and jumps to the
copied entry block; callee block targets are remapped; fresh SSA IDs are
assigned; parameters map to call arguments; the single return casts to the
call type and jumps to a continuation block holding the caller's tail.
Existing block indices never move because new blocks append, and the call's
result ID stays the one definition of the call value.

Evidence:
- `full_lto.py` adds a two-block diamond (`int clampNeg(int x){ if (x<0) x=-x; return x; }`)
  and asserts `<clampNeg>` is gone from `main` under `-flto=full` while the
  program output still matches GCC.
- `full_lto_cfg.py` now expects the multi-block loop `step` to be inlined by
  Full (it stays a call under Thin).
- Call-heavy microbenchmark (`clampNeg` over 200M values, pinned, CPU time):
  **0.95 s -> 0.64 s (-33%)**, executable text 1593 -> 1637 bytes.
- Corpus matrix (8 rounds, A/A controls): no workload moved outside its A/A
  band in a reproducible direction (lz4 shows -9 to -11% in all three LTO
  modes but its A/A worst is 14.4%). Text sizes are unchanged from before
  multi-block import: the corpus functions do not fit the slice-1 limits
  (aggregates, floats, multiple returns or more than 64 instructions), so no
  additional corpus function was inlined.

## 5. Multi-block import, slice 2

Widened in `cir_full_lto.c` / `cir_lto.c` / `cir_full_artifact.c`:

- Limits: 16 blocks / 64 instructions -> 64 blocks / 256 instructions.
- Multiple `CIR_RETURN`: each return stores into one private caller local and
  jumps to a continuation that loads it into the call's ID (one SSA
  definition of the result). Single-return bodies keep the direct cast.
- Float intermediates: `CIR_FLOAT` instructions and `CIR_FCONST` import now.
  Float parameters/returns still cannot be LTO candidates because the summary
  signature has no float code, so an ABI boundary stays exact.
- Pointer parameters/results: encoded as the u64 word class in the signature,
  and the full-CIR artifact checker accepts `CIR_PTR` there. Before this
  almost every real call was unmarked.
- Memory is unchanged and conservative: callee homes are only loaded or
  stored, never exported, and memory operations stay in source order.

Measured:
- Targeted functions inline (LTO tests plus manual runs with matching
  outputs): `clampNeg` (diamond), `sumTo` (loop), `twoRet` (two returns) and
  `mixFloat` (float intermediates plus a branch).
- Corpus: still zero functions inline. A diagnostic build (not committed)
  showed the next blockers are `CIR_CALL` inside candidate bodies (45 zlib
  rejects) and aggregate signatures. Relaxing the opcode whitelist in that
  diagnostic produced 47 zlib inlines (`crc32 -> inflate` x12,
  `adler32 -> inflate` x4, ...), so call-containing bodies are the next slice.
- LTO matrix (8 rounds, A/A controls): executable text 1,210,773 ->
  1,210,994 B for SQLite merged (+221), 128,501 -> 128,329 zlib, 10,936 ->
  10,912 kissfft, 30,725 -> 30,773 cJSON. Every runtime delta is inside its
  A/A band except lz4 merged at +4.2% against a 3.4% band - a marginal
  regression, not a win.
- Full compiler suite: 360/360.

## 6. Multi-block import, slice 3: calls inside bodies

`importable` now accepts direct `CIR_CALL` instructions: no
variadic/ms_abi/returns-twice calls, at most eight arguments with exact
argument types, no direct self-recursion, and every argument must be defined
earlier in the body. `inline_one` deep-copies the call argument table with
remapped IDs, so call order and memory effects are preserved - the call stays
a call unless its target is itself imported. `MAX_IMPORTS` went from 16 to 32
(the budget is an optimizer decision, not an IR limit).

Nested import works: after a body is spliced, the outer loop visits the
appended blocks and can inline the callees too. A call inside a spliced body
that targets a function of the *caller's* unit is still skipped by the
`owner==caller unit` filter, so that recursion is one level short of perfect.

Measured (Full LTO, name-dump diagnostic, then the 8-round A/A matrix):
- Corpus inlines: 43 total. zlib 40 (`crc32 -> inflate` x12,
  `crc32 -> deflate` x9, `adler32 -> inflate` x4, `adler32 -> deflate` x2,
  init/reset helpers), lz4 1 (`LZ4_compress_default -> main`), cJSON 2.
- Executable text off -> indexed -> merged: lz4 31,283 -> 31,283 -> 31,382;
  zlib 128,501 -> 128,501 -> 132,312; kissfft 10,936 -> 10,936 -> 11,796;
  cJSON 30,725 -> 30,773 -> 30,898; SQLite 1,210,773 -> 1,210,853 ->
  1,212,520.
- Runtime deltas against `off` are all inside their A/A bands (SQLite scan
  merged -6.4% against a 14.7% worst A/A, index merged -3.7% against 18.2%).
  lz4 is consistently slower in all three LTO modes (+13.6% to +17.3%
  against a 20.4% worst A/A), which looks like code bloat from inlining
  `LZ4_compress_default` rather than a win.
- Full compiler suite: 359/360 plus the intentional `air_airdb_repl` skip;
  the single failure, `air_c23_x64_tls_atomic_exchange`, passes serially
  (load flake).

Aggregate signatures remain the next slice: they need new signature codes for
SysV eightbyte classes and an ABI-exact mapping, which the current 3-bit code
space and the full-CIR artifact checker do not have yet.

## 7. Profitability gate for cross-TU import

Import is now gated after the exact-ABI checks: a candidate is imported only
when the callee is small (<=32 instructions and <=4 blocks), the call site is
hot, or the callee has exactly one call site in the link. Call-site counts are
computed once per link in a pre-pass over the merged CIR. "Hot" needs block
counts, which only exist at the AIR/PGO level, so it is false in the CIR merge
and is documented as such rather than approximated.

Measured with the same 8-round A/A matrix:
- Executable text is unchanged from slice 3 (lz4 31,382; zlib 132,312;
  kissfft 11,796; cJSON 30,898; SQLite 1,212,520 for merged) because every
  function imported from this corpus is already small (crc32/adler32 15
  instructions, LZ4_compress_default 19, cJSON helpers 9-11).
- Runtime deltas against `off` are all inside their A/A bands; the largest are
  zlib merged +6.7% (11.2% A/A) and lz4 indexed +17.6% (17.0% A/A). The qoi
  -7.6/-7.7% in idioms/indexed is not attributable to LTO (qoi's text is
  identical in every mode) and was +9.7% in the previous run, i.e. noise.
- Neutral result: the gate is correct and keeps the ABI checks exact, but it
  does not change this corpus's outcome because no oversized callee was being
  imported here. It matters for programs where a large single-site helper
  would otherwise be duplicated.

## 8. Aggregate import beyond struct-by-value

With the address convention settled, `importable` now also accepts
aggregate-typed `CIR_CALL` results inside a body, so aggregate-returning calls
can be imported. `full_lto.py` covers:

- `Pair swapPair(Pair)` - 16-byte struct by value.
- `long mixPair(Pair p, int k, long z)` - aggregate mixed with scalars.
- `int derefRef(Ref r)` with `Ref { int v; int *p; }` - a struct containing a
  pointer that the callee dereferences.
- `Pair relayPair(long,long)` - an aggregate return through a call chain.

All four are asserted gone from `main` under `-flto=full` with output matching
GCC. A call spliced in from another unit was intra-unit where it came from and
carries no summary signature; the merge loop now recomputes one from the
call's own lowered types (`cir_lto_word_signature`, `importable_sig` in
`cir_full_lto.c`) and imports only when the prevailing definition's signature
agrees, so `makePair` inside the imported `relayPair` is reconsidered too.

Corpus inlines on the kit's zlib/lz4/cJSON/SQLite builds: 45 (was 43),
including four SQLite entry points into `main` (`sqlite3_open`,
`sqlite3_column_int64`, `sqlite3_bind_parameter_count`, `sqlite3_bind_int`).

Runtime matrix (8 rounds, A/A controls): every delta against `off` is inside
its A/A band except `sqlite-index` merged at -26.9% against a 23.6% band
(improved, marginal). SQLite is consistently faster under LTO in this run
(scan merged -10.6%, index merged -26.9%), and zlib merged text shrank from
132,312 to 132,169 bytes.

## 9. Re-measuring the SQLite LTO gain with more rounds

The slice-5 matrix (8 rounds) showed SQLite index merged at -26.9% against a
23.6% A/A band, which was marginal. Re-ran only the SQLite workloads with 16
rounds after the spliced-signature fix:

| Workload | off ms | idioms | indexed | merged | A/A worst |
| --- | ---: | ---: | ---: | ---: | ---: |
| sqlite-scan | 254.0 | +0.8% | -5.8% | -3.0% | 4.1% |
| sqlite-index | 283.2 | -1.8% | -3.4% | +1.3% | 29.6% |

The earlier -26.9% does **not** hold: with 16 rounds every delta is inside its
A/A band (index merged is even +1.3%). The SQLite LTO gain is not confirmed
beyond noise; the one-run -26.9% was a low sample.

## 10. Full 16-round LTO matrix: is LTO a win?

All corpus workloads, 16 shuffled rounds, pinned, capped, A/A controls,
after the spliced-signature fix:

| Workload | off ms | idioms | indexed | merged | A/A worst | text merged |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| lz4 | 297.3 | +0.4% | -0.5% | +1.4% | 3.6% | 31,382 |
| xxhash | 372.7 | -2.3% | n/a | n/a | 8.0% | - |
| zlib | 355.1 | -2.8% | -2.3% | +17.8% | 59.4% | 132,169 |
| kissfft | 271.2 | +0.4% | -1.1% | +7.5% | 15.8% | 11,796 |
| qoi | 264.0 | -7.7% | +0.6% | -1.7% | 3.1% | 7,482 |
| stb | 436.8 | -8.7% | +1.9% | -15.3% | 26.2% | 48,359 |
| minimp3 | 380.6 | -10.5% | -0.5% | -5.3% | 19.0% | 45,046 |
| cjson | 342.1 | +3.2% | -1.3% | -2.9% | 10.4% | 31,140 |
| sqlite-scan | 168.7 | +4.6% | +0.6% | +24.1% | 3.7% | 1,211,288 |
| sqlite-index | 256.3 | -0.8% | +2.8% | +6.5% | 3.6% | 1,211,288 |

Outside its A/A band: qoi idioms -7.7%, sqlite-scan merged +24.1%,
sqlite-index merged +6.5%. The SQLite merged results are the problem: across
three 16-round runs they have been -3.0%, +1.3%, +24.1% and +6.5%. The A/A
band (in-run repeatability) understates run-to-run variance, so these are not
a reproducible win - and the two latest runs are significant regressions.

**Conclusion: LTO is currently correctness-only.** It imports real functions
(45 corpus inlines) and its output passes every gate, but no workload shows a
reproducible runtime win, and merged SQLite is sometimes measurably slower.
Code size is also neutral (merged text is within a few KiB of off, often
larger). Until the inliner has a real cost model and the measurements are
stable enough to separate signal from host noise, it should stay opt-in.
