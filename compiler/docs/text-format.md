# AIR 3: typed register assembly

`airc` accepts one function per file. AIR 3 borrows
typed registers, labels, and predicate-guarded branches from
[PTX](https://docs.nvidia.com/cuda/parallel-thread-execution/#predicated-execution).
This is AIR syntax, not CUDA PTX. AIR can emit native machine code, WebAssembly, or a JVM class for the supported scalar subset. There are no GPU execution or memory-space semantics.

```text
fn sum i64 i64 %n
    .reg .s64 %sum;
    .reg .pred %more;

    mov.s64 %sum, 0;
loop:
    setp.lt.s64 %more, 0, %n;
    @!%more bra done;
    add.s64 %sum, %sum, %n;
    sub.s64 %n, %n, 1;
    bra loop;
done:
    ret %sum;
```

Start ordinary files with `fn NAME RETURN_TYPE [TYPE [%param] ...]`,
without braces. Volatile memory needs the explicit `air 3.1` header,
on its own line before `fn`.
Named parameters are mutable registers initialized by the caller. Declare
other registers with `.reg .TYPE %name;` (comma-separated names are allowed).
Signatures use `i8/u8`, `i16/u16`, `i32/u32`, `i64/u64`, `f32/f64`,
and `bool`. Register and instruction suffixes spell signed integers
`.s8` through `.s64` and booleans `.pred`; use `.uWIDTH`, `.f32`, or
`.f64` for the other types. Instructions end
with semicolons, labels with colons. One declaration, label, or instruction
per line. Use `//` for line comments in the function body.

| Instruction | Operands |
|---|---|
| `mov.TYPE` | destination, source |
| `add.TYPE`, `sub.TYPE`, `mul.TYPE` | destination, two sources; integers only |
| `div.TYPE` | destination, two sources; `.s64`, `.u64`, `.f32`, or `.f64` |
| `rem.TYPE` | destination, two sources; `.s64` or `.u64` |
| `and.TYPE`, `or.TYPE`, `xor.TYPE` | destination, two sources |
| `setp.CC.TYPE` | predicate destination, two sources; `eq`, `ne`, `lt`, `le` |
| `bra` | label, including forward references |
| `@%pred bra`, `@!%pred bra` | label; fall through if guard is false |
| `ret` | register or literal of the declared return type |

Shorthand operands can be registers or typed literals. Integers accept
decimal or hexadecimal and must fit the declared width. Integer arithmetic
wraps to the instruction width. Float literals use IEEE-754 hex bit patterns. Ordered comparisons use the suffix's signedness for
integers and reject predicates.
Conditional branches only accept `.pred` registers. Predication is
supported on branches, not on arbitrary instructions.

Registers can be assigned many times. A register may be read only if
initialized on every reachable incoming path, including at a join. There
are no user-visible SSA value IDs or phi nodes. The reader keeps current
values as SSA within each basic block and uses AIR slots where mutable
state crosses edges. The existing optimizer and backend handle the result.

## Calls, memory and switches

A fixed-signature call takes a function pointer in a `.u64` register.
The callee's return type is the instruction suffix; argument types come
from their registers. Use `_` to discard the result. For example, libc's
`memcmp` returns a signed 32-bit `int`:

```text
fn compare i64 u64 %memcmp u64 %lhs u64 %rhs u64 %len
    .reg .s32 %result;
    .reg .s64 %wide;

    call.s32 %result, %memcmp, %lhs, %rhs, %len;
    cvt.s64.s32 %wide, %result;
    ret %wide;
```

| Instruction | Operands |
|---|---|
| `call.TYPE` | destination or `_`, function pointer, argument registers |
| `cvt.DST.SRC` | destination, source; integer widening follows source signedness |
| `ld.TYPE` | destination, `.u64` address |
| `st.TYPE` | `.u64` address, source |
| `ld.volatile.TYPE` | destination or `_`, `.u64` address (AIR 3.1 only) |
| `st.volatile.TYPE` | `.u64` address, source (AIR 3.1 only) |
| `memcpy.u64` | destination address, source address, byte count (1–128); overlaps are safe |
| `atom.cas.UWIDTH` | `.u64` destination, address, expected, replacement |
| `switch.TYPE` | selector, default label, comma-separated `key: label` or `low..high: label` |
| `trap` | no operands |

For example, this function performs one read and discards its result:

```text
air 3.1
fn read_once u64 u64 %ptr
    ld.volatile.u32 _, %ptr;
    ret 0;
```

[Volatile accesses](air-volatile-memory.md) are scalar, width-preserving
and ordered at the compiler level; they do not imply atomics or hardware
fences. Native x86-64, AArch64, RV64, s390x and optional E2K implement the
qualifier. E2K enables it by default only when its backend is enabled and
allows an explicit `-DAIR_EXPERIMENTAL_E2K_VOLATILE=OFF`. Native targets
without that contract, WebAssembly, JVM, and AIRBC reject it.

[`volatile_guarded.air`](../examples/volatile_guarded.air) is a numbered
AIR 3.1 example produced with the same memory-record formatter. It takes
`(address, skip)`, reads one 8-byte volatile word only if `skip` is zero,
and returns 42 on both paths. The E2K live runner checks the actual bytes
from `airc emit e2k` in QEMU, including `skip=1` with a null address.

CAS returns the zero-extended prior value, on success or failure.
The suffix gives the atomic access width, not the result width.
Switch cases must be disjoint and sorted in signed 64-bit key order.
See [cas32.air](../examples/cas32.air) and [switch.air](../examples/switch.air).

## Other opcodes

Use `airc opcodes` or [opcodes.def](../include/air/opcodes.def) to look up
less common operations. Those can use
`ir.OPCODE.TYPE DST, A, B, C, AUX, IMM;` with named registers. Use
`_` to discard the result and 0 for unused source fields.
Backends can reject operations that aren't supported on the selected target.

This is the public assembly style. The older numbered AIR 3 records are
still accepted for existing compiler-generated input. An old `air 3` marker is still accepted;
`air 1` and `air 2` markers are rejected. There are up to 64 register/slot
entries, 32 parameters, and 256 named labels per function.

For frontends that already have three contiguous 16-byte operands in memory,
`and.v128.mem %dst, %lhs, %rhs;` (also `or` and `xor`) takes three `.u64`
addresses. It maps directly to `AIR_V128_BIN_MEM` with `AIR_VEC_AND`,
`AIR_VEC_OR` or `AIR_VEC_XOR`. The two 16-byte reads precede the write, so
unaligned and overlapping operands are legal. The C opcode returns the
destination address; the text instruction discards that result. This is
a way to express explicit vector work. For a separate, bounded AOT loop
transform, see [native frame-loop SIMD](backend-notes.md#native-frame-loop-simd).
x64 uses SSE2, AArch64 uses NEON, Wasm uses SIMD, and RV64 uses a base-ISA
fallback that does not assume RVV or hardware unaligned accesses.
