# Native GNU 128-bit vectors on x86-64 SysV

This lane supports `vector_size(16)` (including `__vector_size__`) for
ordinary 8/16/32/64-bit integers, `float` and `double`. It supports allocation and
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
covers direct/indirect calls, named and unnamed vector arguments,
interleaved scalar and XMM arguments, exhausted GPR/SSE banks, multiple
aligned vector stack arguments, records, unions, and exact round-trip bits
including signed zero and NaN payloads. A vector `va_arg` consumes one
16-byte register-save slot or one aligned stack slot. The SSE2 tests check
integer 8/16/32-bit equality and signed greater-or-equal lane masks and
the byte movemask, word equality and byte shift intrinsics. Explicit
equal-size vector casts re-interpret bytes without converting lanes.
The native asm subset permits plain `"x"`, `"=x"` and `"+x"` with up to
two ordinary 128-bit SSE/SSEUP operands in a statement. Unaligned
full-width moves are staged through the reserved XMM scratch registers
inside the measured raw fragment. Tests include mixed GPR/XMM operands,
nonempty templates, and the empty read/write barrier used by
Cosmopolitan. XMM ties, alternatives, scalar SSE operands, and XMM asm
goto are not part of this subset.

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
other vector operators and shuffle/convert builtins, atomic/volatile
accesses, and the Microsoft ABI are outside the verified slice. The
vector syntax is not accepted with SSE disabled. No external frontend is
used.
