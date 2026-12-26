# Native target operations in AIR

AIRcc's `__builtin_ia32_pause()` lowers to a typed `CIR_X64_PAUSE` and
then to `AIR_X64_PAUSE` (`x64_pause` in AIR text). The x86-64 backend
emits the instruction for both SysV and Win64. The instruction does not
read memory or clobber any architectural register, but the operation
orders compiler memory accesses around the hint. It does not emit a
hardware fence. This lets a register remain live across the hint without
treating it as a call or an unknown assembly block.

A second native producer can emit the same operand-free AIR operation
with `AIR_U64` as the placeholder type and all operand fields, `aux`
and `imm`, zero. Do not consume a result from it. Non-x86 targets and
the AIRcc LLVM exporter do not implement this operation. The native
AIRcc LTO artifact profile does not serialize it.

For a HolyC integration, the compiler should opt into this operation at
an explicitly typed spin-hint site. This patch does not change HolyC's
parser or reinterpret any raw assembly, even a blob matching the same
two bytes. Raw assembly's clobbers, labels, relocation and placement
metadata remain independent of typed native operations.

## Prefetch hints

AIRcc's `__builtin_prefetch(address[, rw[, locality]])` evaluates the address
expression normally and emits typed `CIR_PREFETCH`, not an inline-assembly
region. `AIR_PREFETCH` (`prefetch` in AIR text) is a result-less native hint:
`a` is a 64-bit address, `type` is `AIR_U64`, and `aux` is `(rw << 2) |
locality` (read/write = 0/1, locality = 0..3). Other operand fields are zero.
Its address is a real dependency, but the hint is neither an architectural
load/store, an opaque memory barrier, a pointer escape, nor a register clobber.
The x86-64 backend uses ordinary PREFETCHNTA/T0/T1/T2 (write hints share the
same encoding as read without PREFETCHW). AArch64 emits baseline PRFM with
load/store and cache locality selected explicitly. The C frontend drops the
hint on other baseline targets and in the typed LLVM path; any side effects
of computing its address remain. No automatic prefetch insertion, new CPU ISA
requirements, or change to the advertised GNU compatibility version is made.
Direct AIR consumers accept the validated AIR text form, but the scalar
interpreter, AIRBC and LLVM emitter explicitly reject this native-only op.
The legacy full-CIR artifact format has no prefetch wire tag and also refuses
it, without changing its version or repurposing any existing opcode.
