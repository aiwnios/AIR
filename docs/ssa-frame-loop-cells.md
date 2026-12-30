# Initialized native frame loop cells

An entered one-block loop can contain several scalar frame cells updated every
iteration. Canonical SSA already forwards dominating stores and hoists
invariant loads, but its memory facts do not represent the previous
iteration's store RHS as an incoming value. This pass replaces these header
loads with ordinary SSA phis. Stores remain exactly where they were; there is
no delayed writeback or speculative memory access.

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

`AIR_SSA_FRAME_LOOP_CELLS_TRIAL=1` requests the trial on the native x64 SysV
C route; `0` vetoes it. The structural unit extends the existing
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
