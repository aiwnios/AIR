# AIR 3: compiler interchange compatibility

For hand-written assembly, use the [typed register syntax](text-format.md).
This page describes the numbered compatibility records still read by
`airc` for existing compiler-generated inputs such as the LLVM bridge. These producers can
continue emitting the optional `air 3` marker for unmarked code.
When serializing a volatile access, use the explicit `air 3.1` marker
before `fn`. Older readers reject that header rather than silently accepting
an unsupported memory mode.

Run `airc opcodes` to print the complete list. Each value is written as
`ID = OPCODE TYPE A B C AUX IMM`. All fields are explicit; put 0 in unused
fields. Opcode names and field descriptions are in
[`include/air/opcodes.def`](../include/air/opcodes.def). Types are
signed/unsigned integers from 8 to 64 bits, `f32`, `f64`, and `bool`. For
a floating `imm`, use the IEEE-754 bit pattern, not a decimal float. `IMM` accepts unsigned decimal, hexadecimal
bits, or signed decimal; `AUX` is a signed integer. Values are numbered
from zero in function order; operands reference earlier values in the
same block except where an instruction specifically uses metadata.
For an AIR 3.1 `load` or `store`, AUX bit 6 (64) is volatile. The low
four bits give the width in bytes (1/2/4/8); bit 4 is sign extension for
integer loads and bit 5 marks floating memory. Unused operands and IMM must
be 0 for volatile memory records. For example, `load u64` with AUX 68 is
a volatile unsigned four-byte read. A volatile store is effect-only and
must not be referenced as a value. The same AUX works in the explicit
`ir.load`/`ir.store` named escape. Unknown memory flags and volatile AUX
in headerless or AIR 3 input are rejected.

A producer with existing value IDs can ask `air_text_version_header`
for the version line and `air_text_format_memory_record` to write one
canonical scalar memory record. The latter preserves exactly the
representable AUX and rejects a marked access if the producer requests AIR
3. The writer does not serialize the enclosing function or CFG. Its return
value is the required byte length excluding NUL; do not emit the buffer
unless the length is nonzero and smaller than its capacity.

Block terminators are `next`, `ret VALUE`, `jmp BLOCK`,
`jnz VALUE TRUE_BLOCK`, `jmpi VALUE`, `switch VALUE MAP`, and `trap`.

The function signature is `fn NAME RETURN_TYPE [ARG_TYPE ...]`.
Declarations below go between that signature and the first block.
Slots, pins, call arguments, calls and raw byte sequences are numbered
by declaration order, starting at zero.

| Declaration | Fields |
|---|---|
| `slot` | `TYPE` |
| `frame` | `FRAME_SIZE NEG_SPAN EXTRA_FRAME` in bytes |
| `flags` | `IS_VARARG IS_AOT USE_AVX USE_CFG_ANALYSIS`, each 0 or 1 |
| `feature` | Optional target guarantee: `avx2` (x64 with OS YMM support) or `simd128` (WebAssembly). Independent of the scalar `USE_AVX` flag. |
| `pin` | physical GPR number; `pin_get` and `pin_set` use the GPR, `pin_addr` uses its declaration index |
| `bounds` | `BASE SPAN SHADOW FAIL_FN`; addresses must be supplied by the embedding program |
| `callarg` | `VALUE IS_F64` |
| `call` | `ARG_START NARGS RET_F64 IS_VARARG IS_SHORT HAS_VARGC_VAL FRAME_READ_ONLY SHORT_DATA_IDX VARGC_IMM VARGC_VAL`; use -1 for an unused short data id |
| `switchcase` | `KEY BLOCK`; singleton with a 64-bit key |
| `switchrange` | `LOW HIGH BLOCK`; inclusive range in signed 64-bit order |
| `switchmap` | `FIRST COUNT DEFAULT_BLOCK`; case offsets and map IDs are zero-based |
| `raw` | `HEX RELOC_START NRELOCS`; `-` is empty, the relocation table belongs to the host |

Comparison conditions are `eq ne slt sle sgt sge ult ule ugt uge`
in that numeric order (0–9) in `AUX`; floating comparisons only use 0–5.
The `memory` opcode carries a fixed byte-range kind in auxiliary bits 15:8.
Kind 1 (aux 256) snapshots the source before writing the destination (overlaps
are valid); kind 2 (aux 512 + byte) fills the destination with that byte; kind 3
(aux 768) compares for equality, returning 0 equal / 1 different. The immediate
byte count must be 1..128. Fill's only SSA operand is the destination. Copy
and compare have two address operands; reserved kind/payload bits are refused.
The former three opcode spellings are not aliases. Dynamic `memchr` takes an address, needle word and count, returning first
match address or 0; `strlen` returns the bytes before the first NUL. For runtime
lengths or signed libc ordering, use `call` with a caller-supplied pointer;
[compare.air](../examples/compare.air) shows sign-extension of libc's result.
This does not extend AIRBC guest/bundle wire profiles.

For bounded equality, AArch64 compares chunks of 16 bytes with NEON.
WebAssembly can do the same with `feature simd128`; x64 uses 32-byte
chunks with `feature avx2`. Otherwise the target keeps the scalar path.
Unaligned buffers and overlapping input spans are allowed. The final vector
ends at the last requested byte, never beyond it. These are nonvolatile,
non-atomic reads. No target feature is inferred from the machine running
`airc`. With the C API, set the corresponding `AirFunction.target_features`
bits only when the execution target supports them.

On standalone, non-shared Wasm64, `feature simd128` also enables a small
loop recognizer. An ordinary scalar loop that stores an invariant integer,
advances the pointer by the store width, and counts down to zero can use
`i16x8.splat`, `i32x4.splat`, or `i64x2.splat` with `v128.store`; a byte
fill uses `memory.fill` instead. No new source opcode is needed. The emitter
checks the entire span once at the preheader: an out-of-bounds fill still
executes scalar stores up to the exact original trap. A legal partial vector
runs in the original loop. Shared memories, Aiwnios's shared runtime profile,
and polled loops are excluded. This does not vectorize all forms of array
initialization.

The named spelling for a 32-bit atomic compare-exchange is
`atom.cas.u32 %old, %ptr, %expected, %replacement;`. See [cas32.air](../examples/cas32.air).
The exact opcode's width is 1, 2, 4 or 8 bytes. The address must be naturally
aligned. The result is the zero-extended prior value. CAS is strong and
sequentially consistent.

## Typed C semantic records

The numbered syntax also accepts `va_arg`, `va_copy`, `va_end`,
`c_reg_guard`, and the `f80_*` operations defined in `opcodes.def`.
Their fields must satisfy the typed AIR validator, including zero unused
operands and exact scalar carriers, cursor kinds, widths or F80 conversion
kinds. An F80 literal stores its exponent/sign in AUX and its complete
64-bit significand in IMM; hexadecimal IMM preserves every bit.

These are pre-native C semantic operations, not machine instructions or
AIRBC wire opcodes. Text validation preserves the records but does not
supply the separate authoritative C ABI signature (`AirLlvmCSignature`).
The typed LLVM consumer requires that signature from the caller; generic
LLVM emission, native compilation and AIRBC encoding refuse these records.
Neither the text parser nor the scalar memory-record formatter invents a
C ABI or provides a full module serializer.

## Switches

A switch's selector is a word-sized integer or boolean. A map counts
entries, not covered values. Its singleton cases and inclusive ranges must
be disjoint and sorted in signed 64-bit order. Misses go to the default
block, which may be a trap. Multiple entries can share a target. See [switch.air](../examples/switch.air).

All backends try short chains of merged ranges before dispatching individual
keys. A scattered set of keys with one nondefault destination and a span of
at most 64 values can use a bit test. Unless AIR proves the index is in range,
it checks the full selector. On x64 the check can zero the mask with a
conditional move before the register bit test, so it needs no separate
branch. Cases reached through empty default blocks can jump directly to
their body.

Native x64, AArch64 and RV64 emit relative tables for sufficiently dense
maps, otherwise comparisons. Forward-only Wasm uses `br_table` for dense
maps; with backedges it uses the usual block dispatcher and a comparison tree.
The range check is mandatory unless AIR can prove the selector is in range
(e.g. a mask of 7 for cases covering 0 through 7). The default still handles
holes, even when AIR eliminates the range check.

## Emission and relocation

```sh
airc check examples/compare.air
airc emit x64-sysv examples/compare.air compare.bin
airc emit-reloc aarch64 input.air output.bin output.relocs
```

`check` accepts the opcode vocabulary and validates representation. It
does not guarantee emission for every opcode/target/ABI combination.
For example Win64 short calls and unaligned RISC raw assembly are refused
by emission. AIR 3 takes trusted compiler IR, not sandboxed input.
`airc` never executes the output.

`emit` refuses unresolved fixups; `emit-reloc` returns raw code plus a text
sidecar. It is not an object file or a linker. The sidecar header is
`air-relocs 1 TARGET`, followed by `KIND SITE ID ADDEND COUNT`. Count is zero
for generated relocations. For `x64-data`, `x64-short-addr`, and
`x64-short-call`, site is the four-byte displacement field and the PC is
`SITE+4`. `aarch64-relative` describes an ADR at site;
`rv64-relative` describes an AUIPC/ADDI pair starting there. IDs refer to
the host's data/binding table. RISC short refs use a host-populated pointer
slot rather than a direct x64 rel32 call. For `raw`, site is the start of
the byte sequence, ID and COUNT select a range in the host's raw fixup
table, and a descriptor with fixups must not be used more than once.

C/C++ callers can get these records directly with `air_compile_relocatable`.
The original `air_compile` API still refuses unresolved fixups and
host-specific raw/bounds configuration.
