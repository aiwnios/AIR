# AIR efficiency handoff (eff/air-valid-1222)

Branch base: `origin/main` = `34966bc`. Branch commit 34966bc..HEAD, never
pushed. All work verified with the standalone build
(`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DAIR_BUILD_C23=ON
-DAIR_BUILD_TESTS=ON`) and `ctest` 215/215.

## Commits and what each proves

| Commit | Subject | Proof |
|---|---|---|
| `3698a52` | air: scan for F32 once instead of per-value operand loads in air_valid | SQLite object byte-identical (`b8a94a82...`), 4,462.7M -> 4,449.7M instructions (-12.9M, -0.29%) |
| `0c2fd07` | c23: validate CIR opcodes with a range check, not the name table | SQLite object byte-identical (`b8a94a82...`), -2.6M instructions (-0.06%) |
| `e474802` | sched: fold extensions through preceding copies function-wide | SQLite object byte-identical (no foldable copy in the pinned source); +4.5M compile-time for the pass, upstream measured -0.70%/-0.72% runtime and a 0.48% smaller object on the 2.3 MB amalgamation |
| `8dd0878` | sched: reset only used AEGraph hash slots per region | SQLite object byte-identical, within noise (upstream -0.012%) |
| `787f1f4` | x64: branchless copies for exact 1/2/4/8/16-byte sizes | Codegen changed: object 1,695,840 -> 1,695,136 bytes; both SQLite workloads match the GCC reference (scan 85940939, index 40959358); -0.89M compile instructions |
| `4b32645` | x64: zero SSE2 vector registers with one instruction for 16-byte fills | SQLite object byte-identical (`51cb1149...`), -0.28M |
| `0dc1564` | x64: SSE2 all-one fill without a GPR broadcast | SQLite object byte-identical, within noise |
| `d937f36` | c23: lower ffs through the baseline trailing scan | SQLite object byte-identical, within noise; new ffs edge cases in bit_intrinsics.c |
| `e9ef010` | c23: lower clz through the baseline reverse scan | SQLite object byte-identical, within noise |
| `6a5db14` | c23: worklist the scoped-mem2reg liveness fixpoint | SQLite object byte-identical, 4,450.4M -> 4,447.0M (-3.4M, -0.08%) |

Cumulative compile cost on the SQLite amalgamation: 4,462.7M -> 4,447.0M
instructions (-15.7M, -0.35%), with the emitted object 704 bytes smaller.

## A/B runtime effect of the branch (branch vs origin/main)

Both `aircc` variants compiled the SQLite amalgamation; each object was
linked with the same GCC-built bench driver and run pinned to one CPU,
interleaved ABBA, 8 reps per arm and workload. Outputs were identical on both
arms (scan `85940939`, index `40959358`).

| Workload | Arm | Instructions median (range) | Cycles median (range) |
|---|---|---|---|
| scan | base | 4,726,742,854 (4,726,742,838..4,726,743,027) | 1,346,862,956 (1,336,577,122..1,960,926,802) |
| scan | branch | 4,726,740,008 (4,726,739,988..4,726,749,919) | 1,389,031,935 (1,376,513,646..1,498,888,826) |
| index | base | 5,939,065,320 (5,939,065,291..5,939,066,400) | 1,915,895,096 (1,841,915,176..3,098,184,200) |
| index | branch | 5,939,062,482 (5,939,062,452..5,939,063,509) | 1,923,640,262 (1,872,289,019..3,093,029,359) |

The branch executes ~2.8k fewer instructions on both workloads (-0.00006%):
the branchless-copy sequences it shrinks are cold here, so there is no
measurable runtime change. Cycle medians differ by +3.1% (scan) and +0.4%
(index) but the ranges overlap heavily on a loaded machine, so no runtime
regression or improvement is established either way; the object is 704 bytes
smaller and both workloads produce the reference results.

## Next hotspot

After the scheduler (7.9%) and lexer (4.4%) were excluded, the next hotspots
on this branch were `translate` (2.8%), `cir_verify` (2.6%) and
`air_codegen_x64_sysv` (2.1%). `translate`'s line profile pointed at the
scoped-mem2reg liveness fixpoint, fixed by `6a5db14` above.
