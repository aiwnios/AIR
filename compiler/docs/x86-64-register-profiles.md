# x86-64 register and stack profiles

The SysV AMD64 and Win64 backends use an immutable `AirX64AbiProfile`
to describe their register roles and fixed stack geometry. This owns the
argument GPR order, number of argument XMM registers, ordered preservation
and result lanes, two scratch XMM registers, stack slot size, call
alignment and entry residue, and caller home area. The preservation lists
exclude RBP and RSP, which the frame already manages independently.

| Built-in profile | Scalar result | Split result lanes | Stack alignment before call / entry RSP residue | Home area |
| --- | --- | --- | --- | --- |
| SysV AMD64 | RAX or XMM0 | RAX/RDX, XMM0/XMM1 | 16 / 8 | 0 bytes |
| Win64 | RAX or XMM0 | Not part of the native Win64 scalar path | 16 / 8 | 32 bytes |

The compiler's existing SysV and Win64 translation units select a profile
at build time. Incoming and outgoing arguments, register-home selection,
call/return result moves, prologue and epilogue saves/restores, and pins
use those constants. AIR's separately specified `sysv_ret_abi` lanes
continue to use the SysV result banks, and the SysV-to-`ms_abi` call
continues to use the Win64 GPRs and home area. The existing native floating
return emits the XMM result and its RAX bit mirror; this is not a new
requirement on external functions. Native behavior and default selection
do not change.

## Static validation boundary

- Register IDs are already normalized physical x86-64 register indices.
  Each result lane must be unique within its bank and cannot be reserved
  or callee-preserved. For example, saving RAX across an RAX result would
  overwrite the result in the epilogue. Argument/result reuse such as
  RDX or XMM0 is allowed because their lifetimes are distinct.
- The model admits eight-byte slots and 8- or 16-byte pre-call alignment,
  with entry residue derived from the eight-byte return address. A home
  area is caller-owned, word-sized and large enough for each positional
  register slot when present. Larger alignment needs a separately
  specified realignment and frame contract.
- Caller-pop may reclaim home and argument bytes. Fixed callee-pop is
  representable only with no home area and a positive word-multiple
  bound that fits the unsigned `RET imm16` field. A particular plan can
  be zero (plain `RET`), cannot exceed that bound, and cannot be
  variadic. Stack payloads cannot overflow frame/encoded displacement
  bounds. Any extra caller-owned padding or staging is separate.
  `air_x64_stack_pop` never silently switches ownership and leaves its
  output untouched on rejection.

A structurally valid policy is **not** an executable custom ABI. There
is no frontend switch or runtime selector, no new cleanup instruction,
no host/guest bridge, and no flags or FS/GS operations. The
[original TempleOS oracle](templeos-x64-abi.md) separately models its
fixed/caller cleanup selection and uses an original, tighter signed
32760-byte bound. Its behavior is unchanged. For future configurable
profiles, validate the lowering's supported classes and scratch/clobber
assumptions, carry the ABI identity through each call edge (including
function pointers and serialization), and cover both directions against
an independent emitter before permitting code generation.
