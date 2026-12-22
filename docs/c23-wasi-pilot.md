# Wasm-Hosted AIRcc WASI Pilot

This document describes the bounded Wasm-hosted AIRcc pilot that compiles the
real AIR C23 frontend (`airc23-fe`), `libair` x86-64 SysV codegen, and the
integrated ELF64 assembler (`ias`) into a standalone WASI (`wasi_snapshot_preview1`)
executable (`airc23-fe.wasm`).

## Architecture

1. **In-process C23 -> CIR -> AIR -> x86-64 ELF64 `.o` pipeline**:
   - `airc23-fe` accepts `--emit-air-obj`, which runs `cir_compile_air_object()`
     to emit x86-64 assembly into an in-memory stream (`open_memstream` /
     `fmemopen`) and immediately invokes `air_ias_assemble()` in-process to write
     the relocatable ELF64 object.
   - No host compiler, external assembler, subprocess (`fork`/`exec`), or temp
     files are used during compilation.
2. **Cross-host target fidelity**:
   - `AIR_C23_TARGET_X86_64_LINUX_ELF=1` keeps the target predefined macros
     (`__x86_64__`, `__LP64__`, `__ELF__`, `__linux__`, `__SSE2__`, etc.) and
     `__seg_fs`/`__seg_gs` keywords identical when `airc23-fe` is hosted on
     32-bit `wasm32` instead of native Linux x86-64.
   - Inline-assembly measurement and placement proof (`asm_air.c`,
     `cir_air_asm_proof.inc`) use in-memory `air_ias_assemble()` on WASI
     instead of `mkstemp`/`tmpfile`/`fork`/`execlp`.
3. **Pure `wasi_snapshot_preview1` imports**:
   - `compiler/c23/wasi_fs_shim.c` overrides Emscripten
     `libstandalonewasm`'s weak POSIX file syscall stubs (`__syscall_openat`,
     `__syscall_fstat64`, `__syscall_stat64`, `__syscall_lstat64`,
     `__syscall_newfstatat`, `__syscall_faccessat`, `__syscall_unlinkat`,
     `__syscall_getcwd`) directly on top of `wasi_snapshot_preview1` preopened
     directories (`fd_prestat_get`, `fd_prestat_dir_name`, `path_open`,
     `fd_filestat_get`, `path_filestat_get`, `path_unlink_file`).
   - Compiling and linking with `-sSTANDALONE_WASM=1 -sSUPPORT_LONGJMP=wasm
     -sWASM_LEGACY_EXCEPTIONS=0` lowers `setjmp`/`longjmp` (used in
     `static_image.c` and `ias.c`) to standard WebAssembly exception handling
     instead of JS `env.invoke_*` trampolines, leaving zero non-WASI imports.

## Reproducible Build and Verification

All build artifacts live in a disposable directory under `/tmp` (never in the
source tree):

```sh
# 1. Build native baseline (aircc + airc23-fe)
cmake -S compiler -B /tmp/neon-wasi-aircc-pilot/build-native -G Ninja \
  -DAIR_BUILD_C23=ON -DAIR_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/neon-wasi-aircc-pilot/build-native --target aircc airc23-fe

# 2. Build WASI airc23-fe.wasm (isolated Emscripten cache in /tmp)
cp -a "${HOME}/.cache/emscripten" /tmp/neon-wasi-aircc-pilot/em-cache
EM_CACHE=/tmp/neon-wasi-aircc-pilot/em-cache \
  emcmake cmake -S compiler -B /tmp/neon-wasi-aircc-pilot/build-wasi -G Ninja \
    -DAIR_BUILD_C23=ON -DAIR_BUILD_TOOLS=OFF -DAIR_BUILD_TESTS=OFF \
    -DCMAKE_BUILD_TYPE=Release
EM_CACHE=/tmp/neon-wasi-aircc-pilot/em-cache \
  cmake --build /tmp/neon-wasi-aircc-pilot/build-wasi --target airc23-fe

# 3. Run end-to-end verification across -O0, -O1, -O2
python3 compiler/tests/c23/wasi_pilot/test_wasi_pilot.py \
  --work-dir /tmp/neon-wasi-aircc-pilot --opt all --skip-build
```

The test harness (`compiler/tests/c23/wasi_pilot/`):
- Validates that `airc23-fe.wasm` imports **only** `wasi_snapshot_preview1.*`
  functions (15 imports; zero `env.*` imports).
- Runs `airc23-fe.wasm` inside `run_wasi.mjs` (`node:wasi`, `preview1`) with a
  single preopened `/work` directory to compile `fixture.c` (freestanding C23
  with internal and external function calls, conditional branches, `for`/`while`
  loops, and a global counter) directly into `wasi_aircc.o`.
- Verifies byte-for-byte equality between `wasi_aircc.o`, native
  `airc23-fe --emit-air-obj`, and native `aircc -fintegrated-as -c` across
  `-O0`, `-O1`, and `-O2` (including AIR's e-graph scheduler).
- Links `wasi_aircc.o`, `native_aircc_ias.o`, `native_aircc_gas.o`, and `gcc.o`
  outside WASI against the fixed native `harness.c`, executes all four binaries,
  and checks identical stdout output, ELF global symbols, and relocations.

## WASI-hosted `aircc -c`

The same WASI build also provides `aircc.wasm`. The driver invokes the C23
frontend and integrated assembler in-process. It emits one Linux x86-64 ELF
relocatable object from one freestanding C translation unit; the Wasm host is
not the code target. Use an external native linker after compilation.

```sh
python3 compiler/tests/c23/wasi_pilot/test_wasi_driver.py \
  --work-dir "$(mktemp -d)"
```

This test builds both drivers, checks Preview 1 imports, compares the emitted
objects and relocations at `-O0` and `-O2`, and links and runs native AIR and GCC
controls. It also checks diagnostic exits and verifies that failed invocations
do not leave new object files. Prerequisites: Emscripten, CMake, Ninja, Node.js
with `node:wasi`, GCC, binutils, and WABT (`wasm-objdump`).

Hosted headers are not bundled. Linking, assembler inputs, multiple sources,
LTO, and dependency generation are outside this driver slice; those modes are
rejected rather than delegated to host tools. Native `aircc` keeps its existing
process-based path.
