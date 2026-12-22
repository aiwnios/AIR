# AIR

AIR turns typed function IR into native machine code, WebAssembly, or experimental JVM bytecode. We use
it as a code generator for [Aiwnios](https://github.com/aiwnios/Aiwnios):
HolyC is parsed and lowered to Aiwnios's CIR, then to AIR. AIR handles shared
optimizations, register allocation, instruction selection, and emission.
Aiwnios still owns the frontend, runtime, symbol binding, and executable memory.

The standalone C11 library also works without Aiwnios. Its targets are
x86-64 (SysV and Win64), AArch64, RV64GC (LP64D), Wasm32, and Wasm64.
A separate JVM emitter writes a class file for a scalar AIR function.

## What we use it for

- **HolyC JIT and AOT.** The AIR-enabled Aiwnios checkout uses the same AIR
  headers for native JIT code and for ahead-of-time builds, including the
  HCRT bootstrap. The compiler builds AIR in memory. It does not go through
  `airc` or write a text file.
- **Aiwnios Wasm.** The host-integrated Wasm64 path generates HCRT code and
  supports JIT when enabled. It uses Aiwnios's memory, table, and imports.
  The standalone Wasm32/64 modules use a separate ABI; an AIR Wasm32 target
  does not mean Aiwnios itself runs on Wasm32.
- **C23.** The experimental [aircc driver](compiler/docs/c23.md) lowers its original C
  frontend to typed C IR, then to AIR and x86-64 System V machine code. C23
  conformance and ABI coverage are still in progress. See the [current validation,
  known gaps and reproduction steps](compiler/docs/c23-status.md).
- **Backend integration.** LLVM, MIR, and Cranelift are not dependencies
  of the standalone AIR library. Aiwnios retains other backend paths;
  strict AIR mode fails instead of silently falling back.

AIR uses block-local SSA internally. Virtual slots carry values across blocks.
The typed register syntax is the human-readable input, not a second IR or a
different code generator. Source files start at `fn`; the old `air 3` marker
is optional for compatibility.

## Build and run

The standalone build uses the Aiwnios compiler extraction under `compiler/`.
Run these commands from the repository root with a C11 compiler and CMake
3.16 or newer. The native AIRcc frontend additionally requires Linux x86-64.
Node runs the Wasm tests; a memory64-capable engine is needed for Wasm64.
QEMU is useful for cross-target tests and is not required to build AIR.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DAIR_BUILD_TESTS=ON -DAIR_BUILD_C23=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure

./build/compiler/airc check compiler/examples/ascii_upper.air
./build/compiler/airc emit wasm32 compiler/examples/ascii_upper.air upper.wasm
./build/compiler/aircc --version
```

Omit `-DAIR_BUILD_C23=ON` for a library/tools-only build. Bazel builds the
same source tree:

```sh
bazel build //compiler:airc //compiler:aircc
bazel test //compiler:...
./bazel-bin/compiler/aircc --version
```

Standalone AIR does not ship a HolyC source frontend, Aiwnios HCRT runtime
adapters, or the TempleOS product ABI test harness. Those remain in Aiwnios.
AIRVM and the AIRDB artifact readers remain available independently.

Run the resulting module in the same directory:

```sh
node --input-type=module <<'JS'
import { readFileSync } from 'node:fs';

const { instance } = await WebAssembly.instantiate(readFileSync('upper.wasm'));
const { memory, run } = instance.exports;
const text = new TextEncoder().encode('Hello, AIR!');
const bytes = new Uint8Array(memory.buffer);
bytes.set(text);
const changed = run(0n, BigInt(text.length));
console.log(new TextDecoder().decode(bytes.subarray(0, text.length)), changed);
JS
# HELLO, AIR! 4n
```

Here, `0n` is an offset into Wasm linear memory. Native callers pass addresses
instead. Native `airc emit` writes raw function bytes, not a linked executable.
Use `emit-reloc` if the host needs relocation records.

More [runnable examples](compiler/examples/README.md) include a byte-buffer hash, an
audio-sample clipper, a switch, and a call through a C function pointer.

### Call an AIR function from Java

The optional reflection registry and its SDK header `<air/reflect.h>` are
excluded from the default build. Configure with `-DAIR_ENABLE_REFLECTION=ON`
to build and install them. To collect C type metadata explicitly in that build,
pass `-freflection=FILE` for a single native x86-64 C object compilation.
See [airdb's reflection usage](../docs/AIRDB_HOLYC_LIVE.md#interactive-debugger-repl-and-airreflect-integration).

[Backend guide: C and JVM emitters, memory profiles, and current limits](compiler/docs/jvm-backend.md).

`airc emit jvm` writes a real `.class` file directly, without running
`javac`. The output basename names a class in the default package; the
AIR function name becomes its public static method. For example, compile
the [sum loop](compiler/examples/sum.air), then call it from an ordinary Java program:

```sh
out=$(mktemp -d)
./build/compiler/airc emit jvm compiler/examples/sum.air "$out/Sum.class"
javap -classpath "$out" -c -s Sum
cat > "$out/Run.java" <<'JAVA'
class Run {
    public static void main(String[] args) {
        System.out.println(Sum.sum(10L));
    }
}
JAVA
javac -classpath "$out" "$out/Run.java"
java -Xverify:all -classpath "$out" Run
# 55
```

All integer widths and predicates use Java `long` at the method boundary.
`f32` and `f64` use `float` and `double`. Use a simple ASCII class name
and a fresh output path; the CLI won't overwrite an existing class.
Use Java 8 or later to run the generated code.
Scalar arithmetic and control flow can run without an Aiwnios runtime.
The default JVM target rejects raw-pointer operations and native calls.
The unsafe profile can access native memory and call registered functions.
Neither profile emits native relocations, boots the HolyC runtime, or
produces a standalone Java `main`.

### Opt in to native memory from Java

For trusted AIR and application-owned off-heap memory, `jvm-unsafe` enables
plain `ld.TYPE` and `st.TYPE` through the Java runtime helper. It also supports
fixed-size copy, fill and equality (1–128 bytes), and 16-byte bitwise AND, OR
and XOR. Copy supports overlapping ranges, like `memmove`; equality returns
0 for equal bytes and 1 for different bytes, not libc ordering. For example:

```sh
out=$(mktemp -d)
./build/compiler/airc emit jvm-unsafe compiler/examples/native_bump.air "$out/NativeBump.class"
javac -classpath "$out" -d "$out" \
  compiler/runtime/java/air/runtime/NativeMemory.java compiler/examples/RunNativeBump.java
java -Xverify:all -classpath "$out" RunNativeBump
# 42
```

The example allocates, initializes, increments, and frees one 64-bit value.
Addresses are passed as Java `long`. The caller must keep the entire range
valid for the duration of the access. Do not pass null, freed, out-of-bounds,
or untrusted addresses. Invalid accesses can corrupt memory or crash the JVM.
Caller-supplied raw addresses are not bounds-checked. AIR private frame
addresses are separately allocated per invocation, range-checked, and freed
on return or exception. Private frame pointers cannot escape to the caller
or to a registered native routine.

The helper uses `sun.misc.Unsafe`, an unsupported JDK API. OpenJDK can issue
a runtime warning (see [JEP 498](https://openjdk.org/jeps/498)); runtimes that
disable or remove these memory methods cannot run this target. The regular
`jvm` target does not need the helper.

A module host can use `air.runtime.StaticData` to own aligned initialized
blobs, zeroed data, and writable relocation cells at stable addresses in the
current JVM. Keep the owner open for every generated use and close it once
those users stop. Blobs copy exactly the supplied bytes, so include the
terminal zero for C strings. The Bazel sources are available as
`//compiler:jvm_static_data_src`. Raw addresses are not portable across runs
and must not be used after close.

For fixed 64-bit integer and floating-point C calls, see the
[Java 22+ registered native calls example](compiler/docs/jvm-native-calls.md). It
requires the matching native library in the same Java process. A raw address
from a different process is not a valid native call target.

For segment loads, compile `runtime/java/air/runtime/TaskContext.java` and
install the slots the program expects before invoking generated code:
`try (TaskContext.Scope scope = TaskContext.enter(fsOffset, fsValue, gsOffset, gsValue)) { ... }`.
The offsets must match the AIR immediates, including their sign. The values
are supplied by the embedding program; no JVM or native thread state is read.
`TaskContext.setFs(value)` and `TaskContext.setGs(value)` update only the
active scope on the calling thread, keeping its offsets fixed. Closing a
nested scope restores the previous pair, including any earlier updates to it.
A missing scope or mismatched
selector/offset throws `IllegalStateException` rather than returning a fake pointer.
This is available with `jvm-unsafe`, not the standalone scalar target.

## Embed AIR

Use `AIR::air` from CMake or `//compiler:air` from Bazel. A frontend can construct
an `AirFunction` in C or parse text using `<air/text.h>`. Use
`air_compile_copy` when you need to preserve the input IR; the regular
compile path can modify it. AIR takes trusted compiler input and never
allocates executable memory.

- [Inside AIR: Architecture deep-dive (IR, E-Graph/Apter-64 scheduler, PGO, VLIW E2K, backends, formal verification)](docs/ARCHITECTURE.md)
- [Embedding and C API](docs/embedding.md)
- [Custom ABI profiles](docs/abi-custom.md)
- [Non-x64 ABI profile consumption design](docs/abi-non-x64.md)
- [Assembly syntax](docs/text-format.md)
- [Opcode map and target coverage](docs/opcode-map-and-target-coverage.md)
- [Backend details and benchmarking](docs/backend-notes.md)

Extracted from Aiwnios. See [LICENSE](LICENSE). Some instruction encoders
derive from MIR; see [their license](include/air/emitters/LICENSE.mir).
