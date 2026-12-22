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
