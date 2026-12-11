# Runnable AIR 3 examples

Each file defines one function using named registers, explicit widths, and
labels. Native callers pass addresses in `u64` registers. Standalone Wasm
callers pass offsets into the module's exported linear memory, not host
pointers. Lengths describe valid caller-owned buffers; the functions do
not allocate memory or perform I/O.

| File | What it does |
| --- | --- |
| [fnv1a64.air](fnv1a64.air) | Hashes a byte span with 64-bit FNV-1a. The empty input returns the offset basis. This is a non-cryptographic hash. |
| [ascii_upper.air](ascii_upper.air) | Uppercases ASCII in place and returns the number of changed bytes. Embedded NULs and non-ASCII bytes are left alone. |
| [clip_f32.air](clip_f32.air) | Clamps an array of 32-bit float samples in place and returns the number clipped. Pass ordered, non-NaN limits. NaN samples and in-range signed zero are left unchanged. Length is in samples, not bytes. |
| [compare.air](compare.air) | Calls a native C-ABI `memcmp` through a function pointer and sign-extends the result. |
| [copy8.air](copy8.air) | Copies eight bytes, including when source and destination overlap. |
| [cas32.air](cas32.air) | Uses a 32-bit sequentially consistent compare-exchange and returns the prior value. The address must be aligned. |
| [switch.air](switch.air) | Masks a key and dispatches to a dense table of labeled cases. |
| [sum.air](sum.air) | Sums integers from one to the supplied signed limit. |

Run the three buffer examples through the native and WebAssembly test
harnesses from the repository root:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build -R '^air_practical_' --output-on-failure
```

The CMake native harness runs on Linux x86-64 (SysV and Win64 calling
conventions), AArch64, and RV64. The Wasm harness needs Node and skips
Wasm64 if the engine does not support memory64. Tests compare results,
memory contents, and buffer sentinels. An individual example can also be
emitted directly; `airc` produces code or a Wasm module, rather than a native
executable:

```sh
./build/airc emit wasm32 examples/fnv1a64.air fnv1a64.wasm
```
