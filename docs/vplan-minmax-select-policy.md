# Costed integer select and shared flags
The exact counted i32 min/max trial remains gated by
`AIR_EXPERIMENTAL_C_MINMAX_SELECT`. Ordinary witnessed compares and their
already-evaluated operands use CIR_SELECT_COSTED, then AIR_SELECT aux=0.
The explicit `__branchless_choice` retains subop0 and aux=1; this is a
semantic branchless guarantee, not a scalar profitability heuristic. VPlan
selects a native packed min/max lane for either policy only under the
existing opt-in and typed lane proof. The x64 branch-vs-cmov coster remains
separately enabled by `--air-cmov`.

A separate x64 native O3 experiment, `AIR_EXPERIMENTAL_C_LOCAL_MINMAX_SELECT`,
allows source-proved ordinary local i32 operands only in an inlined helper
with an opposite min/max initializer among at most 16 locals. The pair is
a profitability witness, ignoring identity casts on the selected variable
IDs; each actual ternary independently retains its strict source proof.
Unconditionally broad
min/max normalization was rejected: the STBI_NO_SIMD inlined Paeth
predictor regressed gradient PNG ~11% and flat PNG ~18% despite fewer
branches. Its shared condition had been materialized with SETcc, MOVZX,
tested for each consumer, and incurred spill/reload.

With the local trial, a block-local exact two-use relational ICMP with
the same two i32 inputs as a costed SELECT and terminal JNZ can reuse
the existing native compare-select marker. Both original operands remain
live through the terminal. The scalar machine comparison is emitted for
CMOV; the Jcc directly reuses the same EFLAGS only if no intervening
operation or emitted edge move invalidates them. Otherwise it recomputes
the comparison. This never introduces a speculative memory access and
does not eliminate a boolean with another consumer. Win64, debug, inline
assembly, setjmp and long/unbounded windows are excluded.

Pinned upstream STBI_NO_SIMD (stb 21866938dc8288aec83f31bb02e655a0d3847cd7),
all Paeth rows: PNG raw function .text 4315→4233 bytes, frame520→504,
frame references123→117. Seven paired runtime rotations each: gradient
cycles −2.196% (AA +0.356%), noise −2.272% (AA −0.190%), flat +0.364%
(AA −0.308%, retired instructions −4.229%), JPEG +0.120% (AA +0.730%).
All decoded outputs exact. Six other sampled TUs (SQLite, Lua, zlib, xxHash, LZ4, KissFFT) are
byte-identical to the previous narrow baseline after the complementary-pair
gate; pinned STBI is byte-identical to the measured shared-compare candidate. Neither source experiment nor scalar coster is enabled
globally by this work.
