# AIR 1 text format

`airc` accepts one function per file. Lines are whitespace-separated and
`#` starts a comment. A file starts with:

```text
air 1
fn scale i64 i64
block 0
0 = arg 0
1 = const i64 7
2 = mul 0 1
ret 2
```

Number blocks and values in source order from 0. Value IDs are unique in the
function, but use of an earlier value from a different block is an error.
Use slots for state that crosses a block boundary. `set` is numbered but
doesn't produce a usable value. Reads of reachable slots must follow a write
on every possible incoming path.

Types: `i64`, `u64`, and `bool`. Booleans are 0 or 1, including ABI
inputs. Integer arithmetic wraps modulo 2⁶⁴. Constants are decimal or
`0x` followed by hexadecimal bits. Negative decimal constants are only
allowed for `i64`; hexadecimal accepts the full 64-bit bit pattern.

| Instruction | Operands |
|---|---|
| `arg` | parameter index |
| `const` | type, literal |
| `get` | slot index |
| `set` | slot index, value |
| `add sub mul and or xor` | two same-type values; booleans only support bitwise operators |
| `eq ne lt le` | two same-type values; `lt` and `le` use the operand signedness, and don't accept bool |

Each block ends with `ret VALUE`, `jmp BLOCK`, or `br BOOL_VALUE TRUE_BLOCK`.
The false successor of `br` is the next block in source order. The
return value's type must match the function declaration. See
[`examples/sum-ssa.air`](../examples/sum-ssa.air) for a complete loop.

The text format is intentionally smaller than the C IR. No call ABI
extensions, relocation, memory operations, FP, or inline assembly are
accepted. The reader limits input to 256 blocks, 8,192 values, 64 slots, and
32 parameters. This is a local compiler/test format, not a bytecode
sandbox. `airc check` checks the format and the reader's IR rules;
`airc emit` also asks the selected target to generate machine code.
