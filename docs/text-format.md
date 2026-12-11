# AIR 3: typed register assembly

`airc` accepts one function per file. AIR 3 borrows
typed registers, labels, and predicate-guarded branches from
[PTX](https://docs.nvidia.com/cuda/parallel-thread-execution/#predicated-execution).
This is AIR syntax, not CUDA PTX. It emits native machine code or WebAssembly. There are no GPU execution or memory-space semantics.

```text
air 3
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

The signature is `fn NAME RETURN_TYPE [TYPE [%param] ...]`, with no braces.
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
| `and.TYPE`, `or.TYPE`, `xor.TYPE` | destination, two sources |
| `setp.CC.TYPE` | predicate destination, two sources; `eq`, `ne`, `lt`, `le` |
| `bra` | label, including forward references |
| `@%pred bra`, `@!%pred bra` | label; fall through if guard is false |
| `ret` | register or literal of the declared return type |

Shorthand operands can be registers or typed literals. Integers accept
decimal or hexadecimal and must fit the declared width. Integer arithmetic
wraps to the instruction width. Float shorthand accepts decimal literals or
hex bit patterns. Ordered comparisons use the suffix's signedness for
integers and reject predicates.
Conditional branches only accept `.pred` registers. Predication is
supported on branches, not on arbitrary instructions.

Registers can be assigned many times. A register may be read only if
initialized on every reachable incoming path, including at a join. There
are no user-visible SSA value IDs or phi nodes. The reader keeps current
values as SSA within each basic block and uses AIR slots where mutable
state crosses edges. The existing optimizer and backend handle the result.

## Full opcodes and metadata

Use the instruction table in [opcodes.def](../include/air/opcodes.def) or
`airc opcodes` to look up explicit opcodes. An instruction with named
operands can spell out the same fields as an exact IR record:

```text
air 3
fn load_div u32 u64 %ptr u32 %denominator
.reg .u32 %result;
ir.load.u32 %result, %ptr, 0, 0, 4, 0;
ir.udiv.u32 %result, %result, %denominator, 0, 0, 0;
ret %result;
```

The general form is `ir.OPCODE.TYPE DST, A, B, C, AUX, IMM;`.
Use `_` to discard the result and 0 for unused source fields.
Used source fields name registers. `AUX` and `IMM` use the opcode's exact
metadata encoding (e.g. load width in bytes). Use
[explicit records](text-format-v3.md) when numeric value IDs or exact
block/metadata references are needed. Both forms use the same `air 3`
header, `fn` signature, and compiler. Files with `air 1` or `air 2` headers
are rejected. There are up to 64 register/slot entries, 32 parameters, and
256 named labels per function.

For frontends that already have three contiguous 16-byte operands in memory,
`and.v128.mem %dst, %lhs, %rhs;` (also `or` and `xor`) takes three `.u64`
addresses. It maps directly to `AIR_V128_BIN_MEM` with `AIR_VEC_AND`,
`AIR_VEC_OR` or `AIR_VEC_XOR`. The two 16-byte reads precede the write, so
unaligned and overlapping operands are legal. The C opcode returns the
destination address; the text instruction discards that result. This is
a way to express explicit vector work. For a separate, bounded AOT loop
transform, see [native frame-loop SIMD](../README.md#native-frame-loop-simd).
x64 uses SSE2, AArch64 uses NEON, Wasm uses SIMD, and RV64 uses a base-ISA
fallback that does not assume RVV or hardware unaligned accesses.
