# AIR 2: mutable register syntax

`airc` accepts a single scalar CPU function per file. Version 2 borrows
typed registers, labels, and predicate-guarded branches from
[PTX](https://docs.nvidia.com/cuda/parallel-thread-execution/#predicated-execution).
This is AIR syntax, not CUDA PTX. It emits machine code for AIR's CPU
targets. There are no GPU execution or memory-space semantics.

```text
air 2
.func .s64 sum(.s64 %n) {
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
}
```

A `.func` declaration names the return type and the parameters, which are
mutable registers initialized by the caller. Declare other registers with
`.reg .TYPE %name;` (comma-separated names are allowed). Types are `.s64`,
`.u64`, and `.pred`; predicates have values 0 or 1. Instructions end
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

Operands can be registers or integer literals. Decimal and hexadecimal
literals follow [AIR 1's rules](text-format-v1.md). Arithmetic wraps modulo
2⁶⁴. Ordered comparisons use the suffix's signedness and reject predicates.
Conditional branches only accept `.pred` registers. Predication is
supported on branches, not on arbitrary instructions.

Registers can be assigned many times. A register may be read only if
initialized on every reachable incoming path, including at a join. There
are no user-visible SSA value IDs or phi nodes. The reader keeps current
values as SSA within each basic block and uses AIR slots where mutable
state crosses edges. The existing optimizer and backend handle the result.

The original [AIR 1 numbered format](text-format-v1.md) still works for
debugging and machine-generated tests. The text frontend is a scalar
subset of the C IR: no calls, FP, memory operations, relocation, or inline
assembly. The reader limits input to 256 internal blocks, 8,192 internal
values, 64 registers including parameters, and 32 parameters.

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
