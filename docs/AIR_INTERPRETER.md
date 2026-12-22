# Experimental portable scalar AIR interpreter

`air_interpret_scalar` runs the existing public AIR block IR in ordinary
C11. It does not need an AIR machine-code backend, executable memory, a
JIT, LLVM, or a native assembler. The same validated computation can
instead be passed to `air_compile_copy` for native codegen on a supported
target. `air_text_parse` provides the existing source-independent AIR 3
text-to-IR route. The separate `air_bytecode_encode` and
`air_bytecode_decode` APIs implement the binary AIRBC format below.
Neither path opens files or executes code during parsing/decoding.

## Semantic profile 1

* Arguments are counted 64-bit words. Result is one 64-bit word. Types
  admitted in IR are `i64`, `u64`, and canonical `bool` (0 or 1). The
  operation determines signed comparison, division, and arithmetic right shift;
  other integer word operations use unsigned host operations on the bit
  pattern. The return value is the unmodified bit pattern.
* `ARG`, `IMM`, `COPY`, integer comparisons, select, and virtual slots
  are supported. Add, subtract, multiply and negate wrap modulo 2^64.
  Unsigned division and remainder (`UDIV`/`UMOD`) operate on the 64-bit
  unsigned bit pattern. Signed division and remainder (`SDIV`/`SMOD`,
  AIR 3 `div.s64`/`rem.s64`) use two's-complement 64-bit words. Division
  truncates toward zero and a nonzero remainder has the dividend's sign.
  As in AirBcVm, `INT64_MIN / -1` returns the `INT64_MIN` bit pattern and
  `INT64_MIN % -1` returns zero; this VM rule is not a promise about
  native target exceptions. Dividing by zero in either mode reports
  `AIR_INTERPRET_DIV_BY_ZERO` without modifying `*result` (fuel exhaustion
  is checked first).
  AND/OR/XOR/NOT are bitwise. Shift counts are taken modulo 64, matching
  the existing AIR folding helper. SEXT/ZEXT use the low 1/2/4 bytes of a
  word. ZERO tests for zero. Predicates also support AND/OR/XOR and eq/ne.
  `NOP` and `VSET` have no usable result.
* SSA values are local to their block. `VSET` initializes a typed virtual
  slot and may overwrite it; `VGET` of an unwritten slot reports
  `UNINITIALIZED`. AIR 3 rejects reachable reads without definite
  initialization already. No implicit slot zeroing is observable.
* `NEXT`, `JMP`, `JNZ`, `RET`, and explicit `TRAP` are supported.
  Control starts at block zero. JNZ tests nonzero and falls through on
  zero. Each visited value and terminator costs one fuel unit (including
  dead values and NOP); the interpreter does not run optimizing passes
  and fuel is not a measurement of native work.
* Typed validation and profile admission cover all blocks, even
  unreachable ones. `skip_verify` does not bypass this. Invalid metadata
  and out-of-profile operations are rejected before execution. API array
  storage needs to be valid C memory for the declared lengths.
  The interpreter leaves the caller's result unchanged on any non-OK
  status. Its scratch is bounded by the largest block plus the slot count;
  it distinguishes fuel exhaustion, a trap, allocation failure, and
  uninitialized slots.
* Not implemented: narrow arithmetic, FP, switch,
  indirect jumps, pointers or other memory including host frame slots,
  calls/FFI, atomics, inline assembly, target-specific operations, or
  resumable execution. Never interpret some of a function then silently
  fall back to JIT on an unsupported operation.

Native volatile memory is not part of any AIRBC version. The AIR 3.1
text reader can represent native volatile operations, but AIRBC cannot
round-trip that native memory contract. Profile 2 admits only plain
access widths over private guest offsets, and rejects the native
volatile AUX bit. The other existing profiles do not admit memory.

## AIRBC binary format 1.0

One function, no metadata or symbol table. Every multibyte field is written
little-endian; no padding, host pointers or serialized C enums/structs.
Names, source lines, optimizer hints and other target metadata are not
serialized. Serialized argument types are word-only, so only a count is
stored. The layout is canonical: unused fields read as zero and have to
be encoded as zero.

| Offset | Width | Header field |
|---:|---:|---|
| 0 | 8 | Magic bytes: `41 49 52 42 43 0d 0a 1a` (`AIRBC`, CR, LF, SUB) |
| 8 | 2 | Major version (1) |
| 10 | 2 | Minor version (0) |
| 12 | 2 | Semantic profile (1) |
| 14 | 2 | Required features (bit 0 = `AIR_BYTECODE_FEATURE_UDIV`, bit 1 = `AIR_BYTECODE_FEATURE_SDIV`; reject unknown bits) |
| 16 | 4 | Number of word arguments, at most 65,536 |
| 20 | 4 | Number of virtual slots, at most 65,536 |
| 24 | 4 | Number of blocks, 1–16,384 |
| 28 | 4 | Number of instructions, at most 262,144 |

After the 32-byte header:

1. Each slot is a 1-byte type tag: `1=i64`, `2=u64`, `3=bool`.
2. Each block is a 13-byte record: `u32 count, u8 exit, u32 result,
   u32 target`. Blocks identify contiguous runs in the flat instruction
   stream. The counts must sum exactly to the header instruction count.
   Exit tags are `1=NEXT, 2=RET, 3=JMP, 4=JNZ, 5=TRAP`. RET and JNZ
   have a block-local result ID; JMP and JNZ have a function-local target
   block ID. IDs start at zero. Fallthrough is implicit when relevant.
3. Each instruction is a 27-byte record: `u16 op, u8 type, u32 a,
   u32 b, u32 c, u32 aux, u64 imm`. The operand fields are block-local
   IDs referring to strictly earlier instructions; unused fields must be
   zero. The type tag uses the same mapping as slots. `imm` is used by
   IMM (word), ARG (argument ID), VGET and VSET (slot ID). `aux` is used
   by SEXT/ZEXT (width in bytes, 1, 2 or 4) and ICMP (condition tag).

Instruction tags, consecutively from 1 to 22:
`NOP ARG IMM COPY VGET VSET ZERO NEG BNOT SEXT ZEXT ADD SUB MUL AND OR XOR
SHL SHR SAR ICMP SELECT`. Across profiles 1, 2, and 3, tags 25/26
are `UDIV`/`UMOD` (header bit 0) and tags 27/28 are `SDIV`/`SMOD`
(header bit 1). Each bit is set iff its operation pair appears anywhere
in the program/bundle, including unreachable code. The decoder rejects
missing, unused, or unknown required feature bits. All previous encodings
and tag assignments are unchanged; readers that predate a feature reject
images that declare it. ICMP condition tags, consecutively from 1 to 10:
`EQ NE SLT SLE SGT SGE ULT ULE UGT UGE`. All other tags reject.
Neither these tags nor layouts depend on enum ordering or build flags.

The complete encoding length is exactly
`32 + slots + 13*blocks + 27*instructions`, with an 8 MiB library limit.
Decode checks application limits and exact length before allocating IR;
it rejects unknown wire fields, noncanonical records, malformed control
flow, and scalar-profile violations before returning owned IR. The
decoder does not retain the input buffer. Error diagnostics distinguish
invalid input, unsupported version/profile, limit and allocation failure;
a byte offset is provided for wire errors when known.

Use `air_bytecode_function` to borrow read-only IR, or
`air_bytecode_run` with an explicit fuel budget. Re-encoding validated
wire input produces the same bytes.

### `airc` bytecode commands

The `airc` CLI consumes and produces AIRBC directly:

```sh
airc emit-bc [--guest-bytes N] INPUT OUTPUT
airc check-bc INPUT
airc run-bc [--fuel N] [--allow-host-jit] [--entry N] [--max-depth N] INPUT [ARG ...]
```

`emit-bc` encodes one function from AIR 3/3.1 text (profile 1 by default,
or profile 2 with `--guest-bytes`) without overwriting existing output
files. Profile 3 bundle production uses `air_bytecode_bundle_encode`, not
this CLI emitter. `check-bc` validates all three profiles and reports byte
offsets on wire errors. `run-bc` executes profiles 1–3 with a fuel budget of
1,000,000 by default. `--entry` and `--max-depth` are bundle-only options;
bundles reject `--allow-host-jit`. Signed and unsigned division and remainder
are excluded from host-JIT admission. If there is fuel to reach the operation,
a zero divisor reports `AIR_INTERPRET_DIV_BY_ZERO`, not a hardware trap.
This is a portable scalar slice; the excluded operations above remain separate
work.

## AIRBC 1.1 private guest memory (profile 2)

The explicit encoder `air_bytecode_encode_memory` selects this version.
The existing encoder always emits v1.0 and rejects AIR_LOAD/AIR_STORE.
The single-function decoder accepts only version/profile pairs 1.0/1
and 1.1/2. Both profiles use the same required feature bits and arithmetic
tags, with no change to the existing records.

The first 32 header bytes retain their layout, except minor is 1 and
semantic profile is 2. At offset 32 a little-endian u32 declares the
guest region size, from 1 through 65,536 bytes inclusive. The slot table
starts at byte 36. The total size is exactly
`36 + slots + 13*blocks + 27*instructions`; all other quotas remain.
There is no memory payload in the wire format.

Tags 23 (load) and 24 (store) exist only in this profile. Both use a
u64 result tag (2) and `aux` access width 1, 2, 4 or 8. Operand `a` is a
64-bit unsigned **byte offset** regardless of its declared word type;
the store's `b` supplies the word. Unused fields must be zero. Loading
zero-extends the little-endian value; storing writes the low bytes and
has no usable result. Unaligned and overlapping accesses are allowed.
An access costs one ordinary instruction's fuel. If fuel runs out
before the access, execution reports fuel exhaustion. Once reached with
fuel, any range outside the guest allocation reports
`AIR_INTERPRET_MEMORY_BOUNDS` without performing any bytes of that
access. The check is `width <= size && offset <= size - width`, avoiding
an overflowing addition or conversion of an unchecked offset.

Each invocation allocates fresh zero-initialized memory; it is released
on success and all runtime failures. Stores are observable only to that
invocation, and only the return word is exported. There are no memory
capabilities, shared memory, atomics, imported addresses, host I/O, or
native loads/stores. For decoded profile 2 `air_bytecode_function`
returns NULL so offset-based IR cannot be mistaken for native AIR.
`air_bytecode_run` uses only the bounded interpreter for profile 2, even
when the caller requests a native preference. Profile 1 admission is
unchanged.

## Explicit host-native run preference

`AIR_BYTECODE_INTERPRET_ONLY` is the default choice. A caller that
explicitly selects `AIR_BYTECODE_ALLOW_HOST_JIT` may get native
execution on Linux x86-64 SysV for profile 1 only. The native route has its own admission
policy, independent of changes to the interpreter profile:

* At most 6 integer word arguments, 32 blocks, and 128 instructions.
  No virtual slots, external calls, host memory, inline assembly, or
  architectural effects. The admitted value operations are `NOP ARG
  IMM COPY ZERO NEG BNOT ADD SUB MUL AND OR XOR ICMP`.
* Only RET, NEXT, JMP, and predicate JNZ exits. Every explicit edge
  must point strictly forward; implicit fallthrough also advances.
  The proof includes syntactically present blocks, even unreachable
  ones. CFGs with backward edges, even acyclic ones, are interpreted.
* A reverse-order longest-path pass counts the original instructions
  and terminators on the worst path from entry through a return. If
  that cost exceeds supplied fuel, use the interpreter, which may
  succeed for a cheaper path. A successfully admitted native call
  preserves the runtime result and status, not an instruction count.
* The existing AIR x64 compiler is invoked on freshly built scalar IR;
  the current program is revalidated and no frontend callbacks, target
  flags, or side tables are copied.
  Calls use the exact fixed-arity integer SysV prototype. Self-contained
  code is mapped RW for copying, then RX before invocation; the mapping
  is not retained. If the code cannot be generated or mapped executable,
  or on another host, fall back to the interpreter.

The borrowed `air_bytecode_function` view is immutable, including all
array elements. C's shallow `const` does not enforce this. Callers must
not edit those arrays or dispose the program concurrently with a use.

`path` reports the executor actually used. This is not a native
sandbox or a proof that the x64 compiler is bug-free. Use the
interpreter-only mode when a deployment requires keeping bytes out
of native codegen altogether. The native path is disabled on any
non-Linux-x64 ABI and can be compiled out by defining
`AIR_BYTECODE_DISABLE_NATIVE` when building the library.

AIRcc's private CIR LTO carrier is compiler/target metadata for
source-free lowering, not this public AIR representation. LLVM bitcode
encodes LLVM IR and is a distinct export path. Neither is used as input
by this interpreter.

## Bounded in-memory scalar direct-call bundle

`air_scalar_bundle_create`, `air_scalar_bundle_run`, and
`air_scalar_bundle_free` provide an explicit opt-in, interpreter-only
execution path for a bounded set of internal scalar functions
(`1..AIR_SCALAR_BUNDLE_MAX_FUNCS`, at most 64 functions) calling each other
directly:

* Each function declares its exact scalar signature (`arg_types` of `i64`,
  `u64`, or canonical `bool`, and `ret_type`). Direct calls use `AIR_CALL`
  with `is_short = 1` and a validated integer function index in
  `short_data_idx` (`0 <= id < count`). Indirect calls (`is_short = 0`),
  host pointers, imports, callbacks, varargs, stack/FP ABI flags, guest
  memory (`AIR_LOAD`/`AIR_STORE`), and target-specific metadata are
  rejected before execution.
* `air_scalar_bundle_create` validates every function and call site
  (including unreachable blocks and unreferenced call records). Before
  walking IR it caps aggregate values, blocks, slots, call records, call
  arguments, and signature arguments at 16,384 records, then
  deep-copies the verified IR into an opaque immutable bundle. The
  caller's inputs must be readable and stable throughout validation
  and copying; they can be released afterwards.
* `air_scalar_bundle_run` executes on an explicit heap-allocated iterative
  frame stack (no C recursion) with a single program-wide `fuel` budget
  (one unit per visited instruction, including `AIR_CALL`, and per
  terminator) and an explicit call-depth cap
  (`1 <= max_depth <= AIR_SCALAR_BUNDLE_MAX_DEPTH`). Exceeding the depth
  cap reports `AIR_INTERPRET_CALL_DEPTH`; exhausting fuel reports
  `AIR_INTERPRET_FUEL_EXHAUSTED`. Signed and unsigned division or remainder
  with a zero divisor reports `AIR_INTERPRET_DIV_BY_ZERO`. Each call frame has
  independent local SSA scratch and uninitialized virtual slots; caller
  scratch and slots are preserved across nested calls. The initial entry
  frame counts toward the cap. A call needs fuel before it can hit the
  depth cap.
  Failed executions leave the return word and optional fuel-used
  outputs untouched. The two outputs cannot alias. Parallel runs own
  separate frames; callers must synchronize with bundle disposal.
* **Wire and JIT limitations**: AIRBC v1.0 (profile 1) and v1.1 (profile 2)
  still reject `AIR_CALL` and single-function `ncalls != 0`. Multi-function
  bundles are never routed to native JIT codegen; their separate wire API
  is below.

### AIRBC 1.2 direct-call bundle (profile 3)

The explicit `air_bytecode_bundle_encode` and
`air_bytecode_bundle_decode` APIs serialize a verified in-memory bundle
and reconstruct a new one. Use `air_scalar_bundle_run` with that
bundle; the caller still supplies entry index, arguments, fuel, and
depth cap at invocation. The format does not encode process addresses,
host calls, guest memory, callbacks, imports or external names. The
existing single-function loader and JIT reject this version.

All widths below are bytes. Multibyte fields are little-endian. The
20-byte module header consists of the common 8-byte magic, four u16
fields (major 1, minor 2, profile 3, required features), a u16 function
count (1–64), and a zero u16 reserved field. The required features field
uses the same bits and canonical rules as profile 1, across the whole
bundle. The functions follow immediately in function-ID order, starting
at ID zero.

Each function starts with a 24-byte header:
`u8 argc, u8 return_type, u16 reserved=0, u32 values, u32 blocks,
u32 slots, u32 call_records, u32 call_arguments`.
Its payload is the following tables in order:

| Table | Record |
|---|---|
| Parameter types | u8 type for each of the `argc` arguments |
| Slots | u8 type |
| Blocks | u32 instruction count, u8 exit, u32 block-local result, u32 target block |
| Values | u16 op, u8 type, u32 local a/b/c (three fields), u32 aux, u64 imm |
| Call records | u16 target function ID, u16 arity, u32 first index in call-argument table |
| Call arguments | u32 function-local SSA value ID |

Types, exits, and integer condition tags match v1.0. Opcode tags
1–22 match the original scalar operations. **In profile 3 only** tag
23 is direct CALL; its auxiliary field is the function-local call
record index and its ordinary operands and immediate are zero.
Profile 2 memory opcodes (and tag 24) cannot be used in a bundle.
Tags 25/26 (`UDIV`/`UMOD`) and 27/28 (`SDIV`/`SMOD`) use the same
required feature bits as profiles 1 and 2.
Unused value and block fields and reserved header fields must be zero. Unlike the
block-local SSA operand IDs in value records, call-argument IDs are
function-local; validation still requires each argument to be defined
earlier in the calling instruction's own block and have the exact
callee argument type. Calls accept canonical scalar signatures only.

The decoder preflights all section lengths, counts, and maximum 16,384
aggregate records before allocating instruction tables; it rejects
trailing bytes, checks references and canonical fields, then validates
all functions, call records, and exact types through the existing
bundle constructor. The output owns immutable IR and retains none
of the wire bytes. No native route or automatic execution is added.
