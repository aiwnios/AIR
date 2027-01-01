# Initialized native frame loop cells

An entered one-block loop can contain several scalar frame cells updated every
iteration. Canonical SSA already forwards dominating stores and hoists
invariant loads, but its memory facts do not represent the previous
iteration's store RHS as an incoming value. This pass replaces these header
loads with ordinary SSA phis. In load-only mode stores remain exactly where
they were. The separately proved, dedicated-exit writeback is described below;
neither mode introduces a speculative memory read.

The admission uses the existing indexed CFG and AA facts, after other
canonical SSA passes. A unique dedicated entry, a unique self-edge, complete
in-bounds 32/64-bit accesses of the same type, a proven reaching initial
store, and no opaque/intervening alias effects are required. The initial
value is found on a bounded single-predecessor chain; both taken and
zero-trip paths retain their original observable memory writes. The pass
requires at least two cells (at most four per loop), a bounded instruction
and memory-access scan, and the remaining SSA budget. Inline assembly,
setjmp, special placement/CFI modes, and other unsupported frame forms
are excluded. No assumption of whole-frame nonescape is made. A final SSA
verifier is required after admission.

The marked native x64 SysV C O3/aggressive route defaults on.
`AIR_SSA_FRAME_LOOP_CELLS_TRIAL=0` explicitly vetoes it; `1` requests the
original trial. O2 and unmarked library/JIT callers retain their old
defaults. The structural unit extends the existing
`air_ssa_opt` test with a positive two-cell recurrence, zero-trip and
observable-memory checks, and alias, partial-store, volatile, and
missing-initialization vetoes.

Pinned d2c427a corpus evidence with matched input/output receipts:
344 O3 real translation units (including original debug CPython compile
commands); 344/344 OFF and 344/344 ON byte-identical between initial
natural-loop discovery and the cheaper existing-SSA CFG scan. Ten cells
are admitted, eight ordinary XXH32/64 and two Lua formatter cells. All
observed VPlan traces match. This is intentionally a small proof-driven
extension of existing canonical memory forwarding, not a general
loop-load-promotion pass.

The compile-cost control used identical 344-TU object receipts with three
rotated OFF/OFF/ON trials. Relative weighted CPU was +0.1124% (OFF/OFF
+0.1883%), retired instructions +0.0086% (OFF/OFF +0.0006%). The
source-location correction retained all 688 object digests and was re-timed
on the final compiler in a full rotation: CPU +0.0651% (control +0.0540%),
wall -0.0064% (control -0.0001%), retired instructions +0.0099%
(control +0.0026%). The 332/344 pairs with sibling activity at most 2%
showed CPU +0.0516% (control +0.0513%). These costs justify the bounded
O3 policy, not widening the proof.

In matched actual one-shot xxHash workloads on the same core, ordinary
XXH32 was 9.21% and 13.72% fewer cycles at 128B and 64KiB, respectively,
with retired instructions reduced 1.32% and 1.94%. XXH64 cycles fell
2.69% and 1.98%; retired instructions fell 0.69% and 1.59%. All three
rotations matched output and sibling was quiet for these cases. No
runtime improvement is claimed for streaming or XXH3; those shapes are
unchanged. A formatter-heavy Lua C API workload retained exact output with
a small +0.019% instruction increase; its cycle measurements are within
the small control variation. The Lua scan/sort workload was mixed within
controls. No actual stores were removed by the new forwarding proof.

## Dedicated-exit writeback for proven private words

The load-forwarding behavior above stays available without assuming privacy.
On the existing marked native x64 SysV C O3/aggressive route, an additional
step may replace repeated stores with a write at the beginning of the
**dedicated taken exit**. It requires a verified nonescaping complete frame
cell, a direct constant frame address, no possibly aliasing read *or* write in
the loop beyond the promoted pair, and no call, opaque/barrier, volatile,
atomic or explicit division/remainder/prefetch. It rejects a shared or bypass
exit, unusual ABI/exception modes, debug output, and a store with a source
location. The in-bounds scalar write itself cannot introduce a new fault,
and no memory read is moved or added. Stores remain ordered on the exit and
the cheap frame address is rematerialized there, not carried on backedges.

Only after two ordinary exact-typed cells already qualify may one additional
private I64/U64 cell use a typed copy of the exact 64-bit initializing value
on the entered preheader. No sign extension, numeric conversion, partial-width
guess or floating-point/pointer reconstruction is involved. Unknown or
insufficiently initialized bytes keep the old path. Writeback is independently
checked for that cell, and it never displaces a previously admitted cell.

`AIR_SSA_FRAME_EXIT_WRITEBACK_TRIAL=0` vetoes the additional step; `1`
requests it where the initialized-load pass already runs. It is not a request
to enable that pass on O2/FAST, direct JIT or other targets. The existing
`AIR_SSA_FRAME_LOOP_CELLS_TRIAL=0` still vetoes the whole optimization.

In the actual Lua `luaO_pushvfstring` UTF-8 byte loop on x64, the previous
object had 19 loop instructions with three scalar frame stores, one frame
reload and the required byte output. The new object has 15 loop instructions;
only the required byte output remains in the loop. The other previously known
XXH32/XXH64 examples already had no machine stores in their hot loops; no
additional target-runtime benefit is attributed to them.
