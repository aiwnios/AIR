# C23 private popcount loop AIRRule

At native AIRcc `-O2` and `-O3`, an ordinary source-native CIR loop of this
shape can use AIR's portable integer popcount:

```c
int population(unsigned long long word) {
    int count = 0;
    while (word) {
        word &= word - 1;
        ++count;
    }
    return count;
}
```

The generated `cir_private_popcount_loop` dispatch binds a loop head and two
private cells; the sealed proof checks its closed body, predecessor edges,
completely inventoried SSA uses, and the final preheader store of signed
32-bit zero. The word may be unsigned 8, 16, 32, or 64 bits. In the 8- and
16-bit cases the original C integer promotions must be value-preserving.
Each taken iteration drops one set bit and the count cannot exceed 64.
The replacement keeps the zero-trip branch and the final values of both
locals, including when either is read after the loop. It does not impose
a POPCNT-capable baseline on x64.

This deliberately does not cover arbitrary accumulators, signed or
escaping words, volatile or atomic accesses, do-while or externally entered
loops, additional effects, or unrecognized operand and control-flow forms.
The current bounded inventory commits at most one match per function.
Debug, kernel, LTO, LLVM, AIRBC and Wasm lanes do not enable this pass.

The `air_c23_native_popcount_loop` test checks the actual driver, native
code, and outputs at both optimization levels. The optimizer rule generator
also tests misbound capture rejection and checked bootstrap consistency.
