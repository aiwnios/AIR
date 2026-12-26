# Calling a local C function from AIRPL

Native calls are **disabled by default**. With the optional POSIX libffi build, the host may make a particular C function available to an AIRPL script or a REPL. The script cannot load libraries or resolve additional symbols. This is an AIRPL extension, **not Dyalog `⎕NA` syntax**.

```sh
cmake -S . -B build -DAIR_APL_ENABLE_FFI=ON     # needs the libffi development files
cmake --build build --target airpl
```

For example, build your own `libnumbers.so` exporting the fixed C prototype `double scale(int32_t x, double y)`. Give its absolute path and exact prototype at startup:

```sh
airpl --ffi scale "$PWD/libnumbers.so" scale 'f64(i32,f64)' -e "'scale' ⎕FCALL 8 0.5"
```

This invokes `scale(8, 0.5)` and returns its result, not a pointer or a symbol handle. A bare library name is not accepted. The option may be repeated for distinct aliases (up to 64 per context). Aliases and symbol names use ASCII letters or `_` followed by letters, digits or `_` (max 63 alias characters / 127 symbol characters). A binding is finalized only once the signature was validated and its library and symbol have been resolved. It owns its prepared call interface, argument type table and library handle until that AIRPL context is disposed. Ordinary arguments and returns are copied by value; native calls are treated as effectful and must not run under speculative JIT/idiom matching.

A signature consists of a return type and zero to 16 comma-separated argument types in parentheses without whitespace. `i32`, `i64`, and `f64` denote `int32_t`, `int64_t`, and `double` under the platform default C ABI. A `void` return is also allowed and yields `⍬`. Pass `⍬` for a no-argument function, a scalar for one argument, or a vector of scalar arguments. Non-integral floats for integer slots, out-of-range integers, and integers that cannot be represented exactly in double are rejected; boxed items must be scalar. Non-finite inputs and floating results are rejected, as are complex, character and arbitrary-precision numeric arguments. The signature describes scalar values, not array buffers. Variadic functions, pointers (including C strings), structures, callbacks, object handles, and platform-specific calling conventions are not supported.

**Trust boundary.** Only bind code and signatures you control or trust. Loading a shared object runs its native initializers; calling it runs with the process's privileges. Neither the loader nor libffi can verify that the named export is a function, that your declaration matches its real prototype, or that its native code is memory-safe. Incorrect declarations or native bugs can crash the process. Do not bind arbitrary symbols on behalf of untrusted scripts; any script in this process can call the explicitly registered aliases. Signature checks are not a native-code sandbox.

The default build has no libffi dependency and emits an explicit unsupported diagnostic on registration or `⎕FCALL`. The enabled build uses the installed [libffi](https://github.com/libffi/libffi) public API and the POSIX dynamic loader. It does not vendor libffi or make network requests. Linux x86-64 is the validated platform; Windows and cross targets are not enabled. The integration test builds and loads `tests/ffi_fixture.c` with the host compiler. For a test build, also build `air_apl_ffi_fixture` before `ctest -R '^air_apl_ffi$'`.
