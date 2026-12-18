# Native GNU V4SF on x86-64 SysV

This lane supports `float __attribute__((vector_size(16)))` (including
`__vector_size__`) as a distinct, four-lane type. It supports allocation and
layout, assignment and copy, lane indexing, static and automatic brace
initializers, and compound literals. The C IR keeps values in memory and
preserves all 16 bytes across AIR lowering and call boundaries.

The AMD64 psABI classifies the two eightbytes as SSE/SSEUP: the real XMM
argument/result is one full register, not two scalar `double` registers.
Exhausting the XMM bank puts the complete object in a 16-byte-aligned stack
slot. AIR captures an incoming XMM value before allocating or overwriting
argument registers. Outgoing full-width XMM sources are snapshotted before
GPR arguments are rearranged, since their source addresses can also live in
GPRs. The same classification is used for a single-vector record; an overlay
such as `union { V4SF v; float f[4]; }` instead uses two SSE eightbytes.

`check.sh path/to/aircc gcc` links independently compiled units in both
directions and checks all-AIR and all-host controls at `-O0` and `-O2`. It
covers direct/indirect calls, a named V4SF in a variadic function, interleaved scalar and XMM arguments, exhausted
GPR/SSE banks, multiple aligned vector stack arguments, records, unions, and
exact round-trip bits including signed zero and NaN payloads.

The unmodified GCC 15.2 `gcc.c-torture/compile/vector-3.c` and `pr85945.c`
are compile-only controls. Use the pinned test suite checkout with:

```sh
for f in vector-3.c pr85945.c; do
  for opt in -O0 -O2; do
    "$AIRCC" -std=gnu89 "$opt" -c "$GCC_SOURCE/gcc/testsuite/gcc.c-torture/compile/$f" \
      -o "${f%.c}$opt.o"
  done
done
```

This is not generic GNU vector support. Other widths or element types,
vector operators and shuffle/convert builtins, atomic/volatile accesses,
unnamed variadic V4SF arguments, V4SF `va_arg`, and the Microsoft ABI are outside the verified slice. The vector syntax is not
accepted with SSE disabled. No external frontend is used.
