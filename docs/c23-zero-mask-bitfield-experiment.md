# C23 bitfield stores: eliminate zero-mask bytes at the producer

Research base: official main `fad2574321c41254188608b690b3b3a0322e3d72`.
C23/native compiler sources are byte-identical to frozen verified
`fe312876`. Tests use its stage3 AIR-built compiler. This is an experiment:
set `AIR_C23_EXPERIMENT_BITFIELD_ZERO_MASK=1` for native C lowering.
The default and explicit 0 retain existing behavior. The diagnostic
`AIR_C23_TRACE_BITFIELD_ZERO_MASK=/path/to/trace` records function, source
line, field width, bit offset, byte index, admission; do not time with tracing
enabled.

## Why this belongs at the producer

The initial research investigated FTLC's bounded drop-of-loaded-values pass.
AIR already has same-block redundant-store handling in `block_aa.h`,
including exact private-frame alias, width, volatility and value checks.
A conservative post-allocation native x64 census on 160 pinned real
translation units found:

| tier | live memory stores | same-address-ID loaded-value writebacks | exact private noescape frame proof |
|---|---:|---:|---:|
| O2 | 226,657 | 783 | 0 |
| O3 | 223,922 | 777 | 0 |

All 320 instrumented objects matched the original compiler byte-for-byte.
The raw same-address results do not authorize general unknown-pointer DSE:
pointer type or C TBAA alone does not establish writable nonescaping memory,
nor the absence of intervening observable effects. Most raw cases were
single-byte bitfield stores. In an unpacked C bitfield, `bit_offset` can be
greater than seven relative to the allocation-unit start. The original C IR
writer constructs an AND/OR/read/write sequence for every byte through the end
of the field, including leading bytes whose field mask is zero. At that source
producer, the mask directly establishes there are no field bits to write.
The lvalue address and right-hand value already have been evaluated.

The opt-in change skips *only* zero-mask byte operations of ordinary C
bitfield lvalues. The containing lvalue/pointee qualifiers must be known;
volatile, atomic, segmented and unknown forms (including synthetic
initializer lvalues) retain the old behavior. Follow array-to-pointer decay
and explicit address-of back to the original containing lvalue: the existing
frontend can lose an inherited aggregate qualifier during array decay.
Derived pointer arithmetic, conditional/comma expressions and non-array
casts remain excluded rather than introducing a new provenance analysis.
This preserves the baseline access behavior in nested volatile cases without
claiming to repair the pre-existing qualifier propagation issue. The kernel-image and LLVM
source-lowering paths are excluded. Packed bitfield offsets are already
byte-relative; partial-byte read/modify/write of actual field bits, field
value conversion, signedness and lvalue/RHS evaluation are unchanged. This
does not add alias facts, change IR architecture, or introduce a generic
load/store optimization.

## Verification so far (native Linux x86-64)

The new CTest `air_c23_bitfield_zero_mask` checks O0/O2/O3 with selector 0/1
against the GCC oracle; exact byte outputs for volatile and packed functions;
atomic-field extension's old byte output and existing named-segment behavior
unchanged; nested/indexed volatile aggregates and derived volatile-array
pointers; cross-byte, signed whole-byte field, unaligned packed container,
side-effecting lvalue/RHS, neighbors and a 128-bit storage unit with bit
offset 65. It does not claim
atomic-bitfield execution semantics or new segmented aggregate support.

Actual x64 text sizes from the focused test at O2: ordinary 78→70 B,
unaligned 80→70 B, wide 3813→2010 B (frame 0x730→0x430), packed 62 B and
volatile 86 B unchanged. The ordinary function's offset-0 byte read and
write disappear in objdump while the two partial byte RMWs remain.

O2 real corpus: 160/160 explicit OFF objects match frozen stock. Trace bytes
match OFF/ON in all 160. 1,163 of 1,191 zero-mask sites at C lowering admitted
(AIR 610, Git 374, SQLite 131, CPython 48; 28 rejected). 22 objects change;
total text section reduction 15,376 bytes (AIR 8,512, Git 5,024, SQLite 1,488,
CPython 352). No runtime or compiler-time improvement is inferred from size.

Artifacts and exact source manifest are recorded locally under
`~/workspace/air-bench/runs/writeback-fad2574` (census, raw, zero-corpus,
zero-O2/O3 JSONL, build receipts). Timing and full-project/self-host evidence
are separate from this static test.

Final guard O3: 160/160 OFF objects are also byte-identical to stock, 22
ON objects change, the same 1,163/1,191 zero-mask sites are admitted, and
OFF/ON diagnostic traces match. Text decreases 14,896 B (AIR 8,272, Git
4,896, SQLite 1,424, CPython 304). The measured source guard is command
revision `649145a0`; subsequent test/doc changes do not alter the frontend.

One full-160-TU O2 uninstrumented rotated compile round was run with the
timing lock on CPU6 (sibling7 idle). Stock A and AA use the exact same
baseline executable; OFF and ON use the exact same new frontend binary
with explicit selector 0/1. All 640 outputs match the appropriate reference
object bytes.

| arm | total child CPU seconds | total wall seconds |
|---|---:|---:|
| Stock A | 60.962 | 61.312 |
| Stock AA | 60.805 | 61.153 |
| Candidate OFF | 60.819 | 61.192 |
| Candidate ON | 61.064 | 61.434 |

A/A is -0.257% CPU; ON relative to A is +0.169% CPU, and +0.403%
relative to OFF. This full round shows no material compile-speed change.
Do not mistake these timings for the speed of a compiler whose entire
self-hosted binary was compiled with the optimization.

SQLite runtime outputs matched the GCC reference in all 196 observations.
Seven rotated repetitions per tier/case compare independently linked
baseline A/AA and ON, with GCC O2 also timed as an oracle/control at O2.
Median paired CPU changes (%) versus A:

| workload | O2 A/A | O2 ON | O3 A/A | O3 ON |
|---|---:|---:|---:|---:|
| scan | -0.66 | -2.65 | -0.58 | -4.81 |
| index | +0.81 | +1.57 | +1.03 | -0.95 |
| SQL prepare/step | -0.21 | -1.87 | -1.29 | -1.24 |
| create/drop index | -0.50 | -0.10 | +0.72 | +0.22 |

These are mixed results, not a proven general runtime gain. In particular,
the nine skipped-byte sites in `sqlite3VdbeExec` are cursor setup/reuse and
random-rowid flags, rather than the inner aggregation arithmetic; the O2
function shrinks by 80 B and its entry address modulo64 changes between
arms. A matched-entry-PC scan control is needed before attributing the
raw scan difference to the eliminated accesses.

Two additional rotated O2 repetitions select the 22 genuinely changed TUs
plus the eight heaviest unchanged representative controls (one per project,
two AIR backends). No trace during timing. All 880 total compiler outputs
(full round plus subset repeats) match corresponding reference objects.

| subset CPU | repeat 1 vs A | repeat 2 vs A |
|---|---:|---:|
| A/A, 30 TUs | +0.063% | -0.003% |
| OFF, 30 TUs | +0.426% | +0.262% |
| ON, 30 TUs | +0.048% | +0.154% |
| ON, 22 changed TUs only | -0.118% | +0.467% |

The compiler runtime/compile-time cost is effectively neutral at this
experiment's resolution. Do not extrapolate the changed subset to the
entire application.

An additional scan-only control links a 0/16/32/48-byte leading text pad
and matches the actual `sqlite3VdbeExec` symbol entry modulo 64 between
baseline and ON. Two randomized repeats at each of four entry offsets,
A/AA/B, at both O2 and O3 (48 observations, all GCC-oracle identical);
scan iteration count 15. O2 median paired CPU B/A -0.873% (A/A +0.121%),
range -4.19..-0.12%; O3 B/A -0.329% (A/A +0.775%), range -3.45..+0.30%.
The original unaligned scan improvement does not consistently survive
the control; remaining internal layout differences also prevent direct
attribution. No general generated-runtime gain is claimed.

This narrow producer change's strongest evidence is the precise eliminated
byte RMWs and deterministic text reduction, not a general speedup. It
remains opt-in pending source correctness gate and integration decision.

## Strict native self-host: passed

The strict gate froze revision 8e957f6831b0c0550c0395ffbeb83c0bb5355c7d
(frontend and test sources identical to the final sealed patch). Initial
single-CPU host GCC stage0 reached the 360-second whole-build timeout while
building x64_win64; no native stage had started. The same source archive
was byte-compared against a fresh Git export, the original Release CMake
configuration and /usr/bin/gcc were verified, and its incomplete stage0
build resumed with a longer timeout. The local resume script changed only
stage0 directory reuse and source comparison, not native audit, stage
builds/tests or fixed-point criteria. The initial timeout receipt and
script-only diff are preserved alongside the successful report.

With the selector explicitly enabled throughout, all stage1/2/3 builds
verified 56/56 TUs and linked their own native compiler. Native smoke,
driver and preprocessor tests passed in all three generations (9/9).
All 59 stage2 and stage3 object/archive/ELF digests match byte-for-byte.
The selector was independently witnessed by replaying the stage3 main.c
compile from its exact receipt into separate output paths:
ON matches the audited stage3 object SHA-256
59d5f4dc4416180c66d3fddb99f3efc84887407584fcc8becd5444f694c0c3a1;
OFF differs (a61383908f200212e0b88b4309b17e8988c3922c3aae99d6f4f93c80a0f65f91).
The focused semantic/byte regression also passes using the resulting
stage3 compiler (both selectors and the GCC oracle).

Final artifacts: selfhost-final/report.json,
selfhost-final/report-stage0-timeout.json, selfhost-resume.patch,
selfhost-activation.json, zero-timing-{0,1,2}.jsonl,
zero-runtime.jsonl, zero-layout-O{2,3}.jsonl, and the final two
corpus JSONL/trace directories in the run directory above. No new
standalone full upstream project gate was run in this lane beyond the
strict compiler gate, focused regression, real 160-TU corpus, and GCC
SQLite runtime comparisons; the combined integration gate may cover that
suite separately.
