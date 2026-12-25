# Hosted scalar returns-twice control effects in AIR LLVM

The sole C23 AIR LLVM module previously declined a CIR_CALL marked
CIR_CALL_RETURNS_TWICE and rejected explicit returns_twice declaration
attributes. Consequently Lua's luaD_rawrunprotected in ldo.c could not
reach the emitter. The benchmark's LUA_USE_LINUX configuration uses
POSIX _setjmp and _longjmp. Glibc's preprocessed _setjmp declaration has
an ordinary int(pointer) prototype without an explicitly spelled
returns_twice attribute; source CIR already recognizes the exact
setjmp/_setjmp/sigsetjmp/__sigsetjmp names.

Preserve, rather than reinvent, that source-level control effect:

* Share the exact symbol classification with CIR call construction. The
  hosted prototype collector separately validates signed 32-bit int
  result, ordinary pointer parameter and (for the signal-mask variant)
  second signed 32-bit int. The GNU returns_twice attribute on another
  actual external declaration is also authoritative. Merely resembling
  "setjmp" in a function name does not authorize the attribute.
* The typed AIR ABI sidecar carries returns_twice from that declaration
  and from CIR_CALL_RETURNS_TWICE at the checked direct scalar call site.
  The two must agree, in addition to the current source ABI prototype
  comparison. Both LLVM declaration and actual call receive
  returns_twice. The optimizer must not treat a recognized call as a
  single-return ordinary call. The generic/HolyC LLVM interface and
  existing native C ABI lowering keep their behavior.
* The existing CIR nonlocal-call guards already exclude the flagged
  operation from inappropriate source inlining and several private
  local-home transformations. LLVM receives real scalar calls with
  their source-derived effect and retains volatile accesses. Actual
  libc setjmp/longjmp owns the continuation. There are no inline native
  fragments, context syscalls, chain layouts or reimplemented jmp_buf
  pointer operations in this path.
* The paired longjmp/_longjmp/siglongjmp call uses its existing exact
  scalar C ABI. It does not get returns_twice. Its libc nonreturning
  behavior is relied on, not a bespoke context-restoration implementation.
  This change does not broaden propagation of unrelated noreturn attrs.

Scope is hosted x86-64 SysV, external, direct, fixed-prototype scalar
calls only. Decline mismatched known hosted setjmp prototypes, conflicting
return-twice metadata, variadic/non-hosted instances, address-taking of
a returns-twice symbol (cannot propagate source declaration attr through
an arbitrary indirect pointer), definitions with that attribute, and GNU
raw __builtin_setjmp/__builtin_longjmp lowering. Existing aggregate,
non-SysV and machine-assembly limits remain. This is not a general
dynamic context-switching API or an assertion about arbitrary unmarked
nonlocal routines.

## Verification

The cross-TU C regression exercises nested actual setjmp/longjmp,
zero jump result mapping to one, nonzero results, sigsetjmp/siglongjmp
and _setjmp/_longjmp, unchanged automatic values and volatile changed
locals (no read of an indeterminate changed automatic nonvolatile
value). Explicit unrelated external returns_twice source attr is
checked in IR and in a defined ordinary-return control. O0/O2/O3,
GCC and Clang callers, native mode, real thin/full bitcode and mixed
LTO links agree. Every emitted module verifies; unsupported cases
preserve existing output.

Separate real pinned Lua ldo.c object substitution into full Lua links
runs nested protected calls, xpcall error handlers, errors during
coroutine resume and across yield, to-close unwinding, and the original
sort benchmark. Native stock/candidate ldo assembly remains byte
identical across the tested tiers.

For the finite Lua protected-call witness, both attributes, declaration
only, call only, and neither all returned the same observed output.
LLVM 19 did not reintroduce the effect in the neither variant after
default O2 optimization. Do not claim an observed miscompile or that
each individual spelling was independently necessary in that finite
test; emitting both faithfully communicates the source contract (as
Clang does) rather than relying on a particular optimizer behavior.
