# Linking AIR objects with GCC and Clang LTO objects

For Linux x86-64 System V, an ordinary AIR object is a native ELF object.
It can provide and call symbols in a link that also contains a vendor's
LTO objects. Use the linker that understands the vendor's IR.

For example, given `main.c` (AIR) and `worker.c` (the other compiler):

```sh
aircc -O2 -c main.c -o main.o

gcc -O2 -flto -fno-fat-lto-objects -c worker.c -o worker-gcc.o
gcc -O2 -flto main.o worker-gcc.o -o gcc-owns-link
aircc --air-linker=gcc -fuse-ld=bfd main.o worker-gcc.o -o air-owns-gcc-link

clang -O2 -flto=thin -c worker.c -o worker-clang.o
clang -O2 -flto=thin -fuse-ld=lld main.o worker-clang.o -o clang-owns-link
aircc --air-linker=clang -fuse-ld=lld main.o worker-clang.o -o air-owns-clang-link
```

For LLVM Full LTO use `-flto=full` instead of `-flto=thin` when producing
the LLVM objects. LLVM's mode is encoded in the input; LLD consumes real
bitcode even if it is named `.o` or `.bc`. AIR passes raw LLVM modules to
the linker, not the Clang frontend. GNU BFD uses GCC's own plugin for
slim GIMPLE objects. Use `gcc-ar` or `llvm-ar` as appropriate to create
indexed static libraries; normal archive selection applies.

The `--air-linker` argument is a hosted **compiler driver**, not the linker
executable. `-fuse-ld=bfd|gold|lld|mold` selects that driver's underlying
linker; accepting the spelling does not install a linker/plugin or guarantee
that it understands a given input. The tested combinations above are GCC/BFD
and Clang/LLD. Keep compiler, plugin and linker versions compatible.

This does **not** make GCC consume LLVM bitcode, LLD consume GIMPLE, or the
vendor optimizer look inside native AIR machine code. Optimizations across
two vendor IR units are possible; calls crossing the native/IR boundary
remain ordinary ABI calls. AIR's own LTO is documented separately in
[c23-lto.md](c23-lto.md).

The `air_c23_foreign_lto_{gcc,full,thin}` tests verify direct and archive links
with either driver as owner. In addition to executing a callback through AIR
and checking stack and floating-point arguments, they compare disassembly
against a native-only control for the cross-vendor-TU call.

To allow LLVM LTO across AIRcc and Clang modules rather than linking AIR
as opaque machine code, see [opt-in LLVM emission](c23-llvm-bitcode.md).
