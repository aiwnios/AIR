# Link-time optimization with AIRcc

The standalone compiler no longer produces or imports native AIR CIR LTO
artifacts. A native invocation such as `aircc -O2 -flto a.c b.c -o app`
reports an error instead of silently compiling without LTO. Remove the flag
or use `-fno-lto` for ordinary AIR assembly, objects, and executables.

For hosted Linux x86-64 SysV, use [explicit LLVM bitcode output](c23-llvm-bitcode.md)
and a compatible LLVM linker. For example:

```sh
aircc -O2 -emit-llvm -c -flto=thin a.c -o a.bc
aircc -O2 -emit-llvm -c -flto=thin b.c -o b.bc
clang -O2 -flto=thin -fuse-ld=lld a.bc b.bc -o app
```

Use `-flto=full` instead for LLVM Full LTO. The C source still goes through
AIRcc, not Clang; Clang receives AIRcc's LLVM IR only. No LLVM route is
offered for E2K, JVM, or the WASI-hosted AIRcc driver.

The old CMake native CIR LTO, Thin jobs/modes/objects/cache/index, Full
artifact format/CFG, and native integrated-assembler LTO tests are not part
of the active compiler gate. The LLVM and external linker interoperability
tests remain. Aiwnios's product HCRT adapter is independent.
