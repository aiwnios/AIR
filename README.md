# AIR

AIR turns typed function IR into native machine code or WebAssembly. We use
it as a code generator for [Aiwnios](https://github.com/aiwnios/Aiwnios):
HolyC is parsed and lowered to Aiwnios's CIR, then to AIR. AIR handles shared
optimizations, register allocation, instruction selection, and emission.
Aiwnios still owns the frontend, runtime, symbol binding, and executable memory.

The standalone C11 library also works without Aiwnios. Its targets are
x86-64 (SysV and Win64), AArch64, RV64GC (LP64D), Linux-on-Z s390x (64-bit
big-endian ELF), Elbrus E2K (VLIW, jump-only guest ABI), Wasm32, and Wasm64.

## What we use it for

- **HolyC JIT and AOT.** The AIR-enabled Aiwnios checkout uses the same AIR
  headers for native JIT code and for ahead-of-time builds, including the
  HCRT bootstrap. The compiler builds AIR in memory. It does not go through
  `airc` or write a text file.
- **Aiwnios Wasm.** The host-integrated Wasm64 path generates HCRT code and
  supports JIT when enabled. It uses Aiwnios's memory, table, and imports.
  The standalone Wasm32/64 modules use a separate ABI; an AIR Wasm32 target
  does not mean Aiwnios itself runs on Wasm32.
- **C23.** The experimental [aircc driver](docs/c23.md) lowers its original C
  frontend to typed C IR, then to AIR and x86-64 System V machine code. C23
  conformance and ABI coverage are still in progress. See the [current validation,
  known gaps and reproduction steps](docs/c23-status.md).
- **Backend integration.** LLVM, MIR, and Cranelift are not dependencies
  of the standalone AIR library. Aiwnios retains other backend paths;
  strict AIR mode fails instead of silently falling back.

AIR uses block-local SSA internally. Virtual slots carry values across blocks.
The typed register syntax is the human-readable input, not a second IR or a
different code generator. Source files start at `fn`; the old `air 3` marker
is optional for compatibility.

## Build and run

Run these commands from the repository root with a C11 compiler and CMake
3.16 or newer. The native AIRcc frontend additionally requires Linux x86-64.
Node runs the Wasm tests; a memory64-capable engine is needed for Wasm64.
QEMU is useful for cross-target tests and is not required to build AIR.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DAIR_BUILD_TESTS=ON -DAIR_BUILD_C23=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure

./build/airc check examples/ascii_upper.air
./build/airc emit wasm32 examples/ascii_upper.air upper.wasm
./build/aircc --version
```

Omit `-DAIR_BUILD_C23=ON` for a library/tools-only build. Bazel builds the
same source tree:

```sh
bazel build //:airc //:aircc
bazel test //...
./bazel-bin/aircc --version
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

More [runnable examples](examples/README.md) include a byte-buffer hash, an
audio-sample clipper, a switch, and a call through a C function pointer.

## Optional Reflection

The optional reflection registry and its SDK header `<air/reflect.h>` are
excluded from the default build. Configure with `-DAIR_ENABLE_REFLECTION=ON`
to build and install them. To collect C type metadata explicitly in that build,
pass `-freflection=FILE` for a single native x86-64 C object compilation.
See airdb's reflection usage.

## Embed AIR

Use `AIR::air` from CMake or `@air//:air` from Bazel. A frontend can construct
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
