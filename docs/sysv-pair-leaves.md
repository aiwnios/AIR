# Two-word SysV leaf returns

Commit `d92d0bbb` relative to `7cd42efd` targets x86-64 native C at
`-O2` and `-O3`. The user-facing entry point is `aircc`. The existing
`--no-air-c-direct-scalar-homes` option disables the new lowering.
Debug, forced frame pointer, asynchronous unwind, PGO, LTO, kernel and
non-SysV compilations keep the ordinary path.

## Proof and fallback

* The frontend walks the source record type before CIR loses member
  qualifiers. It rejects atomic, volatile and address-space subobjects.
  The bounded leaf proof accepts one to three 16-byte, 8-aligned records,
  each classified as two INTEGER eightbytes and assigned actual GP slots.
  The return type must have that same ABI. A hidden result pointer, a
  mixed SSE bank or a stack-passed record disqualifies the function.
* The proof checks all operands, including uses through constant pointer
  offsets. A parameter must reach its local through a whole entry copy.
  Each field read fits in one word and uses the ordinary integer extension
  rules. Address escape, dynamic indexing, writes to the copy, opaque
  operations and calls abandon the plan. Passing a parameter back preserves
  its incoming bits, including padding. Constant results require all 16
  bytes defined by stores in the return block.
* Existing AIR argument captures feed ordinary scalar slots. Each return
  writes both words to one 16-byte result home. The address remains visible
  to alias analysis. In particular, setting `cir_frame_private` here would
  allow dead-store elimination to remove the result.
* The x64 selector inspects the final AIR independently. It can discard
  the home only when every returning block assembles the result from
  scalar slots or constants, with both consecutive words written in order
  and no other block taking a frame address. RAX is reserved scratch, so
  copying the low word first preserves a possible source in RDX. A fused
  terminal comparison needs no temporary spill slot. If selection fails,
  the normal memory return still works.

## Register pressure

The first version, `67794672`, kept all six argument words live even in
arithmetic trees. In the local `pressure.c` fixture the three-parameter
expression required 16 spill slots, up from 2 with the ordinary frame.
The two-parameter expression required 9, up from 1. Both bodies were
smaller, so code size alone was a misleading measure.

The final plan only accepts simple comparisons, casts and literals, at
most two field reads and one comparison per CIR block, and no additional
scalar exports between blocks. With three register pairs, only full-word
reads qualify. The ordinary frame remains available wherever a proof
fails. For example, the simple three-pair selection still uses a small
frame and no stack transfers of the arguments. The high-pressure test
checks identical default and opt-out text at both optimization levels.

## Reproduction

The test `air_c23_pair_abi_leaf` builds separate caller and callee objects
with AIRcc and GCC in both directions. It also checks native disassembly
and optimization admission. Run the compiler gate from the repository root
with a new output directory. The single-block identity case exercises
the memory return fallback.

```sh
R=$(mktemp -d)
taskset -c 2,4 python3 tests/c23/realbuild/self_host_gate.py \
  --repo "$PWD" --rev d92d0bbb --out "$R/bootstrap" -j2 --timeout 1200
taskset -c 2,4 python3 tests/c23/realbuild/project_smoke.py \
  --cc "$R/bootstrap/stage3/aircc" --bootstrap-proof "$R/bootstrap/report.json" \
  --cache "$HOME/workspace/air-bench/sources" --out "$R/projects" --jobs 2
evidence=$HOME/workspace/air-bench/runs/aggregate-pairs-87c1
cp "$evidence"/{focus.sh,run.sh,replay.py,summary.py} "$R/"
taskset -c 2,4 bash "$R/focus.sh"
bash "$R/run.sh"
python3 "$R/summary.py"
```

The local replay uses the original `selfhost-matched-0d8/result` source,
support and GCC host for `ab1e8b9c` at `-O2`. The second plan uses the
strict gate's source, support and GCC stage 0 for `d92d0bbb` at `-O3`.
Both use the exact 56 production CMake translation units and link both
native executables. Compare only within a plan.

A and AA are byte-identical copies of the AIRcc built by baseline AIRcc.
B is built by patched AIRcc from the same source. G is GCC-built AIRcc.
All four execute the native driver to compile the entire plan. The
baseline producer is the archived Release executable from
`fast-test-combined-fd515f76` (tree `6c8d9ee6`, identical to the base
except for documentation). The patched producer is the GCC-built stage 0.
The harness checks the baseline executable digest.

Each TU runs all four arms in seeded shuffled order. `flock` on
`/tmp/air-bench-timing.lock` and `taskset -c 12` cover each measured
round. CPU sums wait4 user and system time. Wall sums process launch to
exit. RSS is the maximum TU peak in KiB. Hashing, linking and producer
builds are excluded. Separate 997 Hz user CPU-clock profiles sum compiler
periods by executable path, normalizing GCC clone suffixes. The SSA family
includes both `air_ssa_*` and `air_global_ssa_*` to cover inlined work.

## Validation and code generation

The final strict build of `d92d0bbbea114c8060fcbc0ca9c35bbb91bf22f8`
verified 56/56 translation units per stage. All nine native smoke, driver
and preprocessing checks passed. Stage 1 and stage 2 differed on 22
digests. Stages 2 and 3 matched on all 59. Stage 3 passed 264/264
differential ABI checks and all 11 pinned project gates, with 61 audited
objects in ten projects plus the separate TinyCC upstream build and tests.
Both stage 0 and stage 3 passed the focused pair, one-word ABI, record
snapshot, volatile, debug, frame alias and native aggregate suites with
the same pair checksum `64ac5e614e241caa`.

| Compiler source | Function | Copies | Before (bytes) | After (bytes) |
|---|---|---:|---:|---:|
| Historical O2 | air_ssa_meet | 4 | 423 | 232 |
| Historical O2 | air_clat_meet | 3 | 373 | 135 |
| Current O3 | air_ssa_meet | 4 | 438 | 247 |
| Current O3 | air_clat_meet | 3 | 378 | 140 |

In both plans the patch removed four pushes from `air_ssa_meet` and the
168-byte stack reservation. The historical GCC version is 135 bytes.
On current O3 GCC has no standalone symbol. Five producer objects
changed in each plan. In the current plan B matched all 59 stage-1
digests and the rebuild by B matched all 59 stage-3 digests.

### Profile observations

One profiled 56-TU round per plan, in seconds of sampled compiler
user CPU. Values under A are the A/AA midpoint. An absent standalone
GCC function may be inlined into the parent.

| Source | Metric | A | B | G |
|---|---|---:|---:|---:|
| Historical O2 | SSA family | 4.372 | 2.540 | 0.996 |
| Historical O2 | air_ssa_meet | 2.046 | 0.040 | 0.126 |
| Historical O2 | air_ssa_wide_slot | 2.131 | 2.289 | absent |
| Current O3 | SSA family | 1.108 | 0.638 | 0.305 |
| Current O3 | air_ssa_meet | 0.507 | 0.011 | absent |
| Current O3 | air_ssa_wide_slot | 0.480 | 0.515 | absent |

The SSA family dropped about 42% on both plans. The wide-slot work
remains and its standalone sampled time increased in these single
profiles. Compiler layout, inlining and sample variation can change
attribution. Whole-build timing below uses independent unprofiled runs.

### Whole-corpus compilation

Three unprofiled rounds per plan. Each A column uses the midpoint of
the two identical controls per round. Each table entry is a median.
The percentage change is the median of paired B/A changes, which can
differ from the change between marginal medians.

| Source | Measurement | A | B | G | Paired B/A | Absolute A/AA variation |
|---|---|---:|---:|---:|---:|---:|
| Historical O2 | CPU seconds | 32.925 | 30.963 | 16.037 | −5.96% | 0.55% |
| Historical O2 | Wall seconds | 32.964 | 31.003 | 16.072 | −5.90% | 0.69% |
| Historical O2 | Peak KiB | 175154 | 175104 | 172196 | −0.05% | 0.15% |
| Current O3 | CPU seconds | 40.492 | 40.017 | 23.871 | −1.09% | 0.02% |
| Current O3 | Wall seconds | 40.536 | 40.061 | 23.948 | −1.09% | 0.02% |
| Current O3 | Peak KiB | 195002 | 195164 | 192168 | −0.31% | 0.13% |

B used less CPU and wall time in all six paired rounds. Peak memory
showed no consistent improvement. The remaining paired B/G CPU ratios
were 1.931× and 1.678× respectively. The historical baseline driver
matched the original SHA256
`2b67fc52f876217303c1cfe35591d24328bb727210562aaf58cb56ef7ca3dae6`.

All 1,792 compiler invocations completed and all rebuilds linked.
Within each plan all 59 digests matched across A, AA and B and across
repeats including the profile. G was stable within each plan and
differed from A in 22 digests. These are measurements of compiling
fixed source and flags with differently built drivers. They exclude the
cost of producing those drivers and do not establish equal internal
activity between G and A. No helper inlining or SSA source edits were
part of this change.

Local evidence in `~/workspace/air-bench/runs/aggregate-pairs-87c1`
includes per-command rusage and hashes in `rows.jsonl`, link commands,
host executables, disassembly, perf recordings, symbol periods, gate
reports and the replay scripts. `initial/` keeps the pre-guard validation.
The measurements cover a single machine, one profile per plan and three
timing rounds per plan. The full CTest suite was not run.
