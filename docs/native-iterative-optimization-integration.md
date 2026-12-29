# Native iterative optimization integration

Baseline: `9ed9b1ffd65e8b5c3d4e3dd3338eefd873c9c8f2`.
Frozen tested code: `fe3128762347bb8dcf17eb7d08334629390aa3ba`.
Subsequent documentation changes do not change the tested source.

## Default policy

- Native x64 O2/O3 dense cross-block SSA worklist: use a bounded, read-only
  admission scan for at least eight immediately provable seeds before
  allocating the compact reverse-use scratch. Only changed consumers
  are requeued. The broader experiment remains available through
  `AIR_C23_SSA_FIXEDPOINT=1`; `=0` and the existing
  `AIR_NO_SSA_FIXEDPOINT` veto disable it.
- Native O3 unreachable CIR scrub and bounded output-helper inlining:
  separate feature gates; environment overrides
  `AIR_C23_EXPERIMENT_SCRUB_UNREACHABLE=0` and
  `AIR_C23_OUTPUT_INLINE=0`. Keep output-helper inlining opt-in at O2.
- Native x64 SysV O3 adjacent sole-use ZEXT32 arithmetic combining:
  `--no-air-x64-zext32` veto. Keep the previously released guarded
  outer pair-tile independent of these four new passes.
- Do not broadly enable equal-constant phi folding or unconditional late CFG
  constant folding merely to increase the number of rewrites.

## Exact combined correctness and code-size gates

- Release static-archive CTest configuration: 579 passed, three skipped
  (two s390x cases and interactive AIRDB), zero failures, 582 test IDs.
- Strict native O3 self-host: 56 verified TUs per stage, 59 identical
  stage2/stage3 digests, nine smoke/driver/preprocessor checks.
- Eleven O2 upstream project gates including TinyCC's upstream test suite.
- Ten O3 upstream project source sets, 61 translation units. 122 fresh
  default/all-four-veto builds; 61/61 veto objects byte-identical to
  the certified baseline and 38 default objects changed.
  All 33 project/GCC oracle results matched, including three independent
  72,704-result xxHash differential checks. Four prior outer tiles remain.
- Aggregate O3 project object .text: 1,758,480 to 1,716,282 bytes (-2.40%);
  LZ4 alone shrinks by 38,744 bytes. Static size is not a runtime proxy.
- Dense SSA O2 census: all 105 non-AIR external objects unchanged;
  17 of 55 AIR objects changed, -77,507 code bytes (-0.5105%), nine fewer
  reported stack slots, 21,711 replacements and 42,789 worklist pops.
  Retains 97.9% of the broad O2 code-size gain while avoiding sparse
  admissions. O3 49/49 external objects unchanged when only SSA is
  vetoed; AIR 12-object sample -62,056 bytes and ten fewer slots.
  Six relinked compiler smoke checks and 160 GCC-matched sort outputs pass.

Stage3 compiler SHA-256:
`63a67d0abb0e9f08b9cc277ac76a95e6b6233c8f89f4041a191f62178289325e`.
Raw receipts are retained in the benchmark run directories
`combined-iterative-9ed9b1ff` and `ssa-dense-o2-fe312876`.

The individual pass measurements and hazards are documented in
[SSA fixedpoint](ssa-fixedpoint-native-experiment.md),
[CIR scrub](EXPERIMENT_SCRUB_QUIET_DEFAULT_GATE.md), and
[output helper quiet gate](c23-output-inline-quiet-gate.md).

## Combined quiet runtime: native O3

Stock and candidate were linked with matching hot-symbol entry addresses
modulo 64 (0, 16, 32, 48), three rotated A/AA/D rounds per workload on
one reserved physical core. The SMT sibling was idle at the median;
all 72 triads passed the <=10% sibling-busy criterion. All 216 workload
outputs matched GCC. Perf user-space counter groups ran without
multiplexing. BENCH measures the workload region, while instructions and
cycles include the entire process (not just that region).

Paired median change relative to published stock (lower is better):

| Workload | BENCH | Retired instructions | Cycles | BENCH A/A median abs |
| --- | ---: | ---: | ---: | ---: |
| LZ4 | -9.065% | -10.476% | -6.234% | 0.507% |
| SQLite index | -1.816% | -3.976% | -1.124% | 1.054% |
| SQLite scan | -1.195% | -1.091% | -0.160% | 1.374% |
| zlib | -0.133% | -3.491% | -0.263% | 0.499% |
| xxHash | +0.115% | -5.890% | -1.785% | 0.306% |
| Lua | +0.146% | -0.059% | +0.216% | 1.222% |

LZ4 wins in all 12 BENCH/instruction/cycle pairs; SQLite index BENCH
wins 11/12 and retired instructions 12/12. Scan, zlib, xxHash region
and Lua timing changes are within repeat-control variation. In particular,
the xxHash whole-process count reduction is not a hash-region speedup.
No strong regression is indicated by these six measured workloads.
Separate original pass trials measured compilation CPU and wall time;
the combined runtime experiment does not establish a combined compile
speedup. The dense O2 policy is justified by its bounded admission and
static corpus benefit, not a new whole-corpus runtime claim.

Raw runtime.json, runtime-summary.txt, layouts.json, and runtime.py are
retained alongside the O3 object/oracle census.
