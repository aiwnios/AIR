# Experimental LLVM output from AIRcc

Ordinary AIRcc compilation still uses the AIR native backend. To opt in to
LLVM output, first use AIRcc's normal hosted C frontend and then emit LLVM
text or bitcode:

```sh
aircc -O2 -S -emit-llvm air_source.c -o air_source.ll
aircc -O2 -c -emit-llvm -flto=thin air_source.c -o air_source.bc
clang -O2 -c -flto=thin clang_source.c -o clang_source.o
clang -O2 -flto=thin -fuse-ld=lld air_source.bc clang_source.o -o app
```

With `-S`, AIRcc outputs the LLVM IR directly. With `-c`, AIRcc invokes
Clang on the generated LLVM IR, not on the original C source. The wrapper
defaults to `clang` on PATH; use `--air-llvm-clang=PATH` or `AIRCC_CLANG` to
choose a matching LLVM installation. `-flto=thin` writes an LLVM ThinLTO
summary; `-flto=full` or plain `-flto` uses LLVM Full LTO. Omit LTO flags to
write ordinary LLVM bitcode. Use a linker and plugin that support the same
LLVM bitcode version.

LLVM LTO can inline across these AIRcc- and Clang-generated files because
it receives LLVM IR for both callers and callees. That is different from
linking an ordinary AIR native object or an AIR CIR fat object: a vendor
linker still only sees machine code from those AIR objects.

This first output profile targets hosted Linux x86-64 System V and supports
a subset of integer, pointer, `float` and `double` CIR, scalar functions,
basic control flow, prototyped direct and indirect calls, and supported ELF
globals. Floating-point emission uses ordinary (not fast-math)
LLVM operations, preserving ordered comparisons, NaN truth tests, and signed
zeros. There is no constrained floating-point environment mode. Active
`STDC FENV_ACCESS ON` and `STDC FENV_ROUND` pragmas are rejected, including
through `_Pragma`. The exporter also rejects `-fsignaling-nans`.

Variadic calls and definitions support promoted integer, pointer, `double`,
and selected aggregate arguments. Unnamed aggregates may occupy one or two
INTEGER/SSE eightbytes, including mixed classes in either order. If either
register bank lacks space for the whole argument, the entire aggregate goes
on the stack without consuming registers in either bank. Larger or unaligned
packed MEMORY-class aggregates are stack-passed, with up to 16-byte alignment.
Empty and over-aligned records, x87 and SSEUP/vector aggregate classes are
outside this profile.

Use the bundled `<stdarg.h>` for `va_start`, `va_arg`, `va_copy`, and
`va_end`. Pass the original C source, not a preprocessed file that has
already expanded the native backend’s `va_arg` macro.

Addresses and global relocations for external functions use the actual C
prototype, even when the translation unit never calls those functions
directly. An address-only declaration without a supported SysV C prototype
is rejected rather than emitted as an untyped data symbol. Unsupported operations and
ABI contracts are rejected; there is no fallback to compiling C with
Clang. In particular, named aggregate parameters and aggregate return values,
x87 `long double`, vector call ABIs, TLS, inline assembly, debug information,
Microsoft ABI calls, and non-default native backend options are unsupported.

AIR's own CIR Thin/Full modes and LLVM's bitcode modes are separate formats.
See [AIRcc LTO](c23-lto.md) and [mixed native and vendor LTO linking](c23-foreign-lto.md).
