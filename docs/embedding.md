# Embedding AIR

To use an installed SDK, run `cmake --install build --prefix /path/to/air-sdk`,
then configure your project with `-DCMAKE_PREFIX_PATH=/path/to/air-sdk`:

```cmake
find_package(AIR 0.1.0 CONFIG REQUIRED)
target_link_libraries(my_frontend PRIVATE AIR::air)
```

You can also use `add_subdirectory(path/to/air)` and the same CMake target,
or add AIR as a Bazel module and depend on `//:air`. Your C or C++ frontend
only needs `<air/air.h>`. [examples/emit.c](../examples/emit.c) shows how to
declare IR as C literals; [tests/consumer](../tests/consumer) is a separate CMake
project that builds against the installed package.

To accept AIR text inside your own executable, include `<air/text.h>` and
call `air_text_parse(source, length, &error)`. It returns an owned program;
`air_text_function(program)` borrows the lowered `AirFunction` until
`air_text_free(program)`. Pass it directly to the compiler or inspect the
IR first. The parser takes a byte buffer, doesn't keep it, and has no file
I/O. `air_text_name(program)` borrows the declared name for the same lifetime.
`airc` is a thin caller of this same API.

AIR stores SSA values local to their block. Cross-block values go through
virtual slots. On x86-64, a scalar `AIR_ARG` reads the value passed at function
entry, including when evaluated in a later block or on a loop backedge. Put
argument reads at the start of the entry block to avoid unnecessary stack
homes. `air_compile` borrows arrays and optimizes them in place
without copying the input IR; `air_compile_copy` preserves your original
arrays, for example when comparing targets. This C API takes trusted compiler
input, not serialized IR or untrusted binaries.

Descriptor records (`AirFunction`, `AirCall`, `AirRawAsm`, `AirAbiProfile`,
`AirLlvmOptions`, `AirSchedTarget`, `AirPgoEntry`, `AirTierConfig`,
`AirTierHost`) are value types: initialize one before setting fields.
`air_function_init`, `air_call_init`, `air_raw_asm_init`,
`air_abi_profile_init` (or `air_abi_profile_init_preset`),
`air_llvm_options_init`, `air_sched_target_init`, `air_pgo_entry_init`, and
`air_tier_config_init` / `air_tier_host_init` zero the record and install the
documented sentinels. `air_valid` rejects out-of-domain flag, enum, register,
index and capacity fields instead of interpreting uninitialized bytes; an
array you grow yourself must be zeroed per entry before it is filled.

AIR supports `f32` and `f64`. On native targets, RV64 floating point requires
the F/D extensions and uses LP64D. The existing float
arithmetic opcodes take `f32` or `f64` operands of matching width;
`fconvert` changes the width explicitly. Float loads and stores use the
floating-point bit in `aux` plus a byte width (36 for `f32`). The legacy
ABI fields named `param_f64`, `ret_f64`, and `is_f64` indicate the
floating-point register class; the SSA type determines precision. A C
variadic caller must widen `f32` to `f64` before passing it. The RISC
backends use ordinary SSA register/stack slots for single-precision bits
and FP registers for arithmetic and ABI moves; RV64 re-boxes singles
when loading them into FP registers.

The freestanding cross-architecture execution test can be run with
`tests/test_risc_f32.sh path/to/airc`. It needs Clang, LLD, and
`qemu-aarch64` and `qemu-riscv64` on PATH (or set `QEMU_AARCH64` and
`QEMU_RISCV64` to the emulator binaries).

The integer types `i8/u8`, `i16/u16`, and `i32/u32` use the same
opcodes as `i64/u64`. A shared pass normalizes narrow SSA results before
the usual optimizer and register allocator; arithmetic wraps to the
result width. Signed operations such as `sdiv`, `smod`, and `sar`
sign-extend operands from their declared widths. Widening a signed value
with `copy` sign-extends it; widening an unsigned value zero-extends it.
The pass also applies the target's narrow integer ABI extension where
necessary. The lower-level emitter headers expect already legalized
integer IR; use `air_compile` to run the full pipeline.

The PTX-style AIR 3 spelling `add.u8`, `add.s32`, and `add.u64`
produces `AIR_ADD` with the corresponding type, exactly as if an embedder
filled in an `AirValue` in C. Floating spellings `add.f32` and `add.f64`
produce the existing `AIR_FADD`. Named syntax and compiler-generated records lower to the same IR.

Unhandled operations or target features fail compilation instead of emitting
placeholder machine code. Use `air_compile_detailed` to get the reason and,
when known, the input line. The CLI reports this diagnostic and exits
nonzero without creating a partial output file.

The library API returns self-contained machine code and never allocates
executable memory. For host relocations or lower-level control over the
passes, use the headers directly (`AIR::headers` or `//:headers`).
Use one layout family per translation unit. The host owns symbol resolution,
address fixups, debug metadata, memory protection and code publication.


## JVM class files

Include `<air/jvm.h>` and pass the function, a class name, a method name, an
empty `AirMachineCode`, and an optional `AirCompileError` to
`air_compile_jvm`. The emitter borrows the IR without modifying it. On
success the buffer owns a complete class file; release it with
`air_machine_code_dispose`. Use a slash-separated internal class name such
as `example/math/Sum` for a named Java package. The CLI instead uses the
output basename and the default package. No JDK is required to build the
compiler or emit a class, and there is no native relocation sidecar.

The C ABI flags distinguish float from integer, not `f32` from `f64`.
The emitter therefore needs a typed `AIR_ARG` for each float parameter
and a typed return for a float result. It rejects ambiguous signatures
instead of guessing precision. Named parameters in text assembly produce
an `AIR_ARG` even if their value is never used.


### Off-heap loads and stores (experimental)

Use `air_compile_jvm_unsafe` with the same arguments as `air_compile_jvm`.
A generated method with plain `AIR_LOAD` or `AIR_STORE` needs
`air/runtime/NativeMemory` on its classpath. Build the [runtime source](
../runtime/java/air/runtime/NativeMemory.java) with a JDK. CMake installs
the source under `share/air/jvm` by default; Bazel exposes it as
`//:jvm_runtime_src`. A C-only build still needs no JDK.

Addresses use `long` and refer only to live off-heap data owned by the
application. Ordinary loads/stores support integer widths 8/16/32/64 and
`f32`/`f64`, including unaligned accesses, in the process's native byte
order. Atomics, fences, segmented accesses, stack/frame addresses, raw
assembly, and calls through pointers are not provided. This API has no
provenance, lifetime, or range enforcement. Do not use it to run untrusted
AIR. Use `air_compile_jvm` to keep native memory inaccessible to emitted
code.


### Link several AIR functions into one JVM class

Use `air_compile_jvm_module` from `<air/jvm.h>` to emit a module. Supply
a list of named `AirJvmMethod` records and `AirJvmGlobal` records. For each
method, bind a call instruction's AIR value index to the destination method's
module index. Bind each symbolic global base value to the corresponding
global's module index. AIR validates signatures and lowers those bindings to
direct class-local calls and private static 64-bit fields, initialized once
per loaded class. A caller can reach the same global from any method in the
module. Symbolic addresses aren't exposed as native pointers.

The structured API takes borrowed AIR functions; it does not parse source
names or discover native symbols. A frontend such as Aiwnios resolves those
names and supplies the bindings. Module globals currently support direct
64-bit integer load/store. Raw native memory is an explicit module option;
registered native calls still use the separate single-function unsafe API.

If your frontend has module startup code, use
`air_compile_jvm_module_init` with that code's ordered array of
zero-parameter method indices. Duplicate indices repeat the corresponding
method. The JVM initializes all fields first, then calls these methods in
order and ignores their return values. This runs as normal Java class
initialization, so an exception ends initialization and leaves the class
unusable. An empty array emits the same class as `air_compile_jvm_module`.

For explicitly trusted Java runtime shims, use
`air_compile_jvm_module_linked`. Each `AirJvmImport` names a class, an
accessible static method of that class, and its JVM descriptor. Call binding
index `nmethods + i` selects `imports[i]`; smaller indices still select
local methods. Descriptors accept `J`, `F`, and `D` parameters, with
`J`, `F`, `D`, or `V` for the return. For example, an import named
`example/runtime/Bootstrap`, `initialize`, `(J)V` calls the Java method
`public static void initialize(long task)`. Ordered initializers still name
local methods, which in turn may call imports. A void import follows the same
no-result rules as a local void method.

Imports use direct JVM static linkage and do not require native-memory mode.
AIR rejects descriptors that don't match the AIR call and the JVM resolves
the actual class and method at runtime. There is no reflection, native symbol
search, automatic C fallback, or static-interface method support.

For addressable data such as a Java-owned native blob or relocation cell,
enable native memory and bind each address value with
`AirJvmMethod.addresses`. Its binding index selects `imports[index]`
directly, without adding the local method count. The import must be an
accessible class static method with descriptor `()J`. Each execution of
the bound instruction calls the provider for a live native base address and
adds the byte addend of `AIR_DATA_ADDR`, if present.
`AIR_SHORT_ADDR` has no addend. These bindings can't overlap scalar-global
or symbolic-callee bindings. The provider and its host own the memory and
must keep it live and in bounds until generated code stops using it.

For a native-memory JVM module with embedded bytes, use
`air_compile_jvm_module_with_data` and bind each `AIR_DATA_ADDR` value to a
blob table index. The classfile owns the bytes; compile and runtime do not
depend on the compiler's input pointers. Blobs allocate lazily, preserve
alignment, and remain distinct by index and defining class loader. An index
keeps one mutable address throughout the class lifetime. Keep the generated
`Class` reachable until every escaped raw pointer is unused. Include
`air.runtime.ModuleBlobs`, `StaticData`, and `NativeMemory` in the Java
runtime. Individual blobs must be 1–32,767 bytes, with power-of-two alignment
up to 64; the sum of padded blob extents must fit within 64 MiB.

### JVM native bit operations

The unsafe JVM memory profile supports `AIR_BITOP` with a 64-bit address
and signed 64-bit bit index. It returns the previous bit, as 0 or 1. The
index chooses byte `base + (bit >> 3)` and the low three bits select a
lane inside that byte, including for negative indices. In `aux`, the low
bit requests locking and the remaining bits select test, set, reset, or
complement (0–3). Tests are ordinary reads even when the lock bit is set,
matching the x64 emitter. Unlocked mutations use ordinary byte accesses.

Locked mutations use a volatile 32-bit native compare-and-swap loop and
change only the selected bit. The base may be unaligned, as in a packed
structure. The selected byte must belong to a live, writable naturally
aligned 4-byte word. The runtime CAS always addresses that aligned word,
regardless of the base's alignment.
This access footprint differs from native x64's memory operand; the CAS
uses the host's byte order, while bit numbering in each byte is unchanged.
For private frames AIR checks the complete byte or CAS word before access.
For caller memory the host owns that bounds and lifetime contract. A plain
access is not a substitute for an atomic access to shared memory.
