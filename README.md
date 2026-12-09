# AIR

AIR is a C11 block IR and little-endian machine-code generator. It has no
dependency on a parser, MIR, Cranelift, an executable allocator, a loader, or
an operating system runtime. It emits x86-64 SysV/Win64, AArch64 and RV64GC.
It does not currently have a Wasm emitter.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/air_emit
# or: bazel test //...
```

[examples/emit.c](examples/emit.c) declares a function as C literals and
requests raw machine code for all four targets. Value operands are indices
of previous operations in the same basic block. Cross-block values go through
virtual slots. Function, block and value storage is mutable and borrowed:
`air_compile` optimizes the arrays in place, so rebuild a literal before
emitting it for a second target. IR is trusted compiler input; this is not
a validator for untrusted binaries or serialized IR.

For consumers that need embedded relocations or host-specific calling
conventions, include the appropriate layout header directly. Include only
one layout family per translation unit. The low-level emitter returns byte
offsets and relocation records to the host, which owns symbol resolution,
host-call conventions, debug metadata, memory protection and code publication.
The high-level `air_compile` wrapper only returns self-contained code and
never makes it executable. The two emit paths use the same backend code.

Aiwnios embeds these headers and compiles them in its existing backend
translation unit. Its HolyC-to-AIR lowering is the only IR conversion;
there is no serialization, extra copy, or wrapper call at the boundary.
Aiwnios decides when to run CFG/LICM/SSA/inlining and which host imports
and bindings satisfy those passes. AIR does not inspect Aiwnios state.

Extracted from Aiwnios. Distribution terms are in [LICENSE](LICENSE).
Selected instruction encoders derive from MIR; see
[its license](include/air/emitters/LICENSE.mir) and the file headers.
