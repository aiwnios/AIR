# Straight-line packing of private frame values

AIRcc's native x86-64 AOT backend enables private-frame straight-line SIMD
packing at `-O1`, `-O2` and `-O3` (also `-O`, which means `-O1`). Disable it
with `--no-air-frame-slp`. With no optimization level, or at `-O0`, `-Og`,
`-Os` or `-Oz`, it remains off unless explicitly requested. Last explicit
enable/disable wins. The producer's safety proof is required at every level. This is separate from the counted-loop
vectorizer. No loop, intrinsic, or target-specific source is required.

For example, four consecutive statements of the form
`h.d[i] = h.a[i] ^ h.b[i];` for constant `i=0,1,2,3` on 32-bit elements can
become two unaligned 16-byte reads, one packed XOR and one 16-byte write. The
storage must be proven private to the function, e.g. a local aggregate copied
from an external input. Operations through arbitrary parameter pointers do
not qualify. Use `-fverbose-asm -S` to see pack counts for functions where a rewrite actually ran.

With packing enabled, the x86-64 backend also packs non-trapping ADD and
SUB for 8-, 16-, 32- and 64-bit lanes using SSE2. The result is modulo the
lane width, and carries do not propagate between lanes. Narrow inputs can
promote to int: low bits of the sum or difference survive the final unsigned
store unchanged. Full-width signed results are conservatively excluded. Unlike
ADD, a SUB with operands reversed in just one lane cannot be packed.
AArch64 arithmetic stays scalar, and `-mno-sse` retains scalar x86 code.

## Library contract

Call `air_slp_pack_frame(target, &function, AIR_SLP_PLAIN_FRAME)` from
`air/slp.h` on writable, valid AIR **before** calling the regular compile
entry point. Supply this certificate only when the producer knows that
ordinary accesses to the function's local frame are not volatile or atomic
and their individual width/order is not observable. Ordinary unannotated AIR
loads and stores alone do **not** prove this. Pass zero when unsure; no
library compilation entry point enables the transformation implicitly.
The AIRcc producer checks the typed CIR before supplying the certificate.
Also pass `AIR_SLP_LANE_ARITH` to certify non-trapping modular arithmetic
effects; bitwise-only certificates retain their old behavior. Keep checked
arithmetic and traps explicit: hiding them violates the contract.

The pass packs one complete 16-byte AND/OR/XOR stream of 1-, 2-, 4- or 8-byte
elements at a time on x86-64 SysV/Win64 and AArch64. It accepts ascending,
constant-displacement, in-bounds local frame accesses, including identical
in-place lanes or overlapping *read-only* inputs. Partially overlapping
source/destination ranges, escaped addresses, intervening observable or
potentially trapping instructions, unsupported targets, and live intermediate
results all decline. It does not widen general pointer accesses, vectorize FP
or unsupported arithmetic, extract values back into registers, or change the CFG.

The pass only replaces a complete 16-byte group: from sixteen byte lanes down
to two doubleword lanes. Two doubleword lanes can be marginal for code size;
the heuristic does not imply all workloads become faster.
Search is capped at 4,096 AIR values, 128 blocks, 512 values per single-block
window and 16 packs per function. It uses no heap allocation. Debug callbacks,
calls, raw assembly, atomics, setjmp and no-SSE functions are excluded.
Run `ctest -R '(air_slp|air_c23_frame_slp)'` for library/driver coverage.

No option transport for retired native CIR LTO is built.
