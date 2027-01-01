# C23 LLVM emission: one AIR backend

`aircc -S -emit-llvm source.c -o source.ll` lowers the C frontend's
typed CIR through the ordinary CIR-to-AIR lowering and emits LLVM text
using the common AIR LLVM backend. `-c -emit-llvm` assembles that same
text using Clang's IR reader; `-flto=thin` or `-flto=full` select its
bitcode serialization. Clang does not parse C source. The direct CIR
instruction exporter and its route selector have been removed.

The module adapter keeps source C ABI metadata (prototypes, narrow
integer extension rules, target ABI, function attributes/visibility,
global object bytes/relocations and symbol identity) separate from
AIR's internal carriers. It validates function/call boundaries, scalar
instruction types, and actual effects before emitting. One buffered
module is published only on success. A rejected request has no fallback
to a different exporter and does not replace an existing output.

Shared source-CIR optimization now admits direct scalar parameters,
small and branchy inlining, proven callbacks, scalar TBAA metadata,
terminal return simplification, source-UB-only branch folding, fixed
memory builtins and proven byte-loop forms whenever the established
tier, target, effects and type proofs permit. Explicit private-copy loop
requests retain their existing legality checks. This does not imply
those alias tags are emitted as LLVM TBAA metadata or that native
VPlan/SSA/register allocation/code scheduling runs on this output path.
Native-only feature and platform checks remain. Real traps are not
source UB; disabling distinct-unreachable does not enable the unsafe
legacy native trap-folding pass in LLVM emission.

Current explicit scope: hosted Linux x86-64 SysV scalar signatures up
to 64-bit integer/floating/pointer carriers, fixed indirect calls,
direct promoted-scalar variadic calls and scalar va_arg definitions,
ordinary fixed memory copies up to 1 MiB (without widening AIR_MEMORY copy mode),
local frame alignment up to 16,
bounded CFG functions up to 4096 source blocks (with branch expansion capacity),
ordinary symbol linkage, hidden/protected visibility and semantic
interposition, with source inline attributes on admitted definitions.
For an ordinary fixed object copy larger than 128 bytes, the original CIR_COPY
proves the exact source addresses and constant byte count of the shared native
memmove-shaped AIR_CALL. The typed LLVM resolver carries a separate synthetic
copy marker and checks its fixed pointer/pointer/size ABI, then emits the
overlap-safe LLVM memmove intrinsic. An ordinary C call to a function named
memmove remains an ordinary call; it does not obtain the marker. Volatile or
atomic whole-object copies, underproven alignment/layout and unbounded size
remain rejected. The existing AIR_MEMORY copy mode contract stays 1..128 bytes.

Fixed aggregate signatures and calls use source-proven SysV eightbyte
classes and exact field coercions. Register-class records support admitted
ordinary nonoverlapping scalar fields, mixed INTEGER/SSE lanes, and the
16-byte SSEUP vector case. Memory-class records up to 128 bytes include
ordinary nested memory layouts and packed unaligned records. The physical
signature accounts for the implicit sret GP slot, independently counts GP
and SSE registers, and rolls all lanes back to byval memory if either bank
is exhausted. The emitter retains source-aligned private byval copies and
reconstructs exact return homes. No ABI is guessed from machine register
assignment. The recursive register-class proof also admits supported
nested records, fixed arrays and unions whose alternate members have a
consistent source-proven eightbyte coercion. Incompatible pointer/integer
alternatives, unresolved SSE lane shapes, bitfields, qualified/volatile/
atomic fields, x87 aggregate ABI, objects exceeding this bounded ABI size,
and over-alignment remain outside this checkpoint.
Aggregate variadics and aggregate returns-twice are intentionally excluded.
Label-derived computed goto supports proved
function-local immutable target tables, explicit blockaddress and bounded
indirectbr destinations, not arbitrary integer-to-code pointers.
Hosted direct fixed-scalar external returns-twice declarations and calls
preserve exact source attributes or checked known setjmp signatures;
see air-llvm-returns-twice.md. Unsupported definitions, function address
escape and indirect/variadic/aggregate returns-twice remain rejected.

The exact empty tied +r GNU register guard on a scalar 32/64-bit
integer or 64-bit pointer is supported as opaque inline LLVM asm,
preserving volatile and read/write operand semantics. Nonempty asm,
other constraints, clobbers and unproven forms remain rejected.

Fixed-prototype scalar indirect variadic calls carry the exact declared prefix
and source-promoted scalar tail in the same LLVM function type as direct
variadics. Old-style calls, aggregate/extended variadic arguments and indirect
returns-twice remain unsupported. Other aggregate and extended ABI values
(notably x87 arguments/results), unsupported atomic/TLS/assembly/linkage/attribute
forms, over-aligned local frame slots, dynamic VLAs, and unsupported
targets still receive explicit diagnostics. Native AIR support for a
feature does not establish LLVM emission support. The regression tests
retain the native wide/aggregate ABI oracle and distinguish these
limitations from accepted LLVM correctness. No claim of full prior
direct-exporter feature parity is made.

See `c23-va-source-unification.md` for standard va_arg source handling
and cross-target compatibility. Tests cover genuine native peer links,
Full/ThinLTO, shared-library interposition, preprocessed source,
defined FP boundaries and a fused-libm control, concrete backend
rejections, and preservation of preexisting outputs.

### SysV extended scalar internals

Ordinary non-volatile/non-atomic x86-64 80-bit floating values have 16-byte aligned homes with exact 10-byte numeric payloads. The shared CIR-to-AIR lowering emits typed semantic F80 operations for literals, arithmetic, comparisons and conversions to/from ordinary scalars; the common LLVM consumer uses `x86_fp80`, including exact hexadecimal constants. Loads/stores copy only the 10-byte payload. There is no conversion through binary64, native helper-name inference or alternate CIR exporter. Native code generation retains its existing x87 legalizer. AIRBC and non-LLVM code generators refuse the new pre-native semantic operations. Extended arguments/results (including varargs), volatile/atomic extended operations, non-x86 floating layouts and explicit unsupported floating-environment modes are not admitted. Valid C in-range integer conversions truncate toward zero; no out-of-range C-cast result is promised.

Ordinary one-key switch tables use the shared dynamic CIR/AIR switch storage.
The checked module allows at most 4,096 cases per table and 32,768 across each
function, within the existing block/value budgets. All case keys must be
strictly ordered and all targets valid; GNU range cases remain outside this
source subset. The common LLVM emitter also validates raw AIR descriptor
extents, key ordering/overlap and targets, and independently bounds the total
number of expanded keys. Neither native switch policy nor wire IDs change.


### Fixed SysV 128-bit scalar integers

Exact signed/unsigned CIR integers of width128, size16 and alignment16 are
admitted for ordinary storage, arithmetic, shifts, comparisons, casts and
fixed scalar calls. Native address-carried wide homes remain unchanged; the
typed LLVM route emits explicit whole-i128 semantic AIR operations instead
of rediscovering source width from limb instructions. Integer conversions
truncate or extend the exact source representation; FP conversions use
LLVM i128 conversions for defined C values. The existing mathematical
overflow lowering is admitted for source-proven wide integer operands and
result storage. These pre-native ops have no AIRBC mapping; non-LLVM code
generators and VM reject them. Native wide lowering remains unchanged.

For hosted x86-64 SysV the logical signature distinguishes signed/unsigned
i128 from records. Return is two INTEGER eightbytes. With two GP registers
available the parameter becomes two i64 pieces; otherwise the complete
argument is passed as an explicit `ptr byval(i128) align 16` memory value,
leaving an unassigned GP register available to subsequent scalar arguments.
This follows the [x86-64 psABI classification and passing
rules](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex).
Clang19's ordinary i128 memory IR was observed to disagree with GCC14 and
native AIR on a five-GP-then-i128-then-scalar signature (following scalar
goes to stack instead of the available GP register). That pre-existing
cross-compiler mismatch is not emulated. Unaffected Clang19 signatures
remain interoperable. Wide varargs/returns-twice, volatile/atomic wide
objects, other widths/alignments, and F80↔i128 casts remain outside this
initial typed LLVM subset. No out-of-range C shifts or integer cast result
are promised.

The i128 and aggregate classifiers share **one** physical plan. A hidden
sret slot consumes one GP register before ordinary arguments; register
aggregates consume all required GP/SSE slots or none; an i128 consumes two
GP slots or one aligned byval memory argument, never a partial GP pair.
The mixed-ABI regression compares separate translation units in both
directions against GCC and native AIR, including after hidden sret, full
SSE exhaustion, and a two-INTEGER record after five used GP registers.
Clang19 is also tested where its independently observed five-GP i128
disagreement does not apply. This is a fixed-signature SysV checkpoint,
not an assertion of all aggregate/extended C ABI coverage.
### Experimental direct entry-local binding

`-O3-aggressive` (or `--air-direct-locals` as an explicit override) additionally binds eligible
read-only scalar entry-prefix locals directly to their already-converted
initializer CIR value. It is the same source policy for native and typed
LLVM output, limited to O1+ without debug and subordinate to
`--no-air-direct-scalar`. `--no-air-direct-locals` vetoes just this transformation. No backend or serialized IR field is required.
The whole-function object mutation/address scan and bounded uninterrupted
declaration-prefix proof are retained: uninitialized, non-scalar,
volatile/atomic, escaped, captured, register-bound or cleanup objects
do not qualify; computed goto (including static label tables), nested
functions, returns-twice/nonlocal barriers, and unsupported initializer
forms conservatively block the applicable bindings. The local-only
computed-goto/wrapped call veto does not alter the existing parameter
classification. `AIR_MEM_ORIGIN_CENSUS=1` reports `locals_direct`.
