# x86-64 ELF integrated assembler gates

Run the default checks with:

    python3 tests/c23/ias/check.py /absolute/path/to/aircc

Each AIRcc invocation requests `-fintegrated-as`, poisons `AIRCC_AS` and places traps for `as` and the usual target-prefixed names at the front of PATH. When strace works, all candidate descendants are traced too, to catch an absolute assembler pathname bypassing PATH. Use `--require-trace` for release verification; without ptrace a green result only excludes the trapped routes. The separate host compiler/linker acts as an oracle and intentionally runs outside these restrictions. No whole-object byte identity is assumed.

* Core: a host-compiled main and an AIRcc-compiled DSO, then the opposite direction. GNU ld or the host linker must accept PIC relocations with `-z text`. Known runtime values cover an externally supplied function pointer, hidden read-only table, replaceable weak implementation, and an undefined weak function both absent and overridden. ELF symbol binding and section flags are checked before linking. Runs both GCC and Clang if installed; select explicitly with repeated `--host-cc`.
* Invalid standalone assembly and invalid inline assembly must produce a diagnostic, return failure, and leave **no object file**. An opted-in driver that cannot implement `-m16` or `-Wa,--fatal-warnings` must not silently drop it or call an external assembler. If support is added, replace the relevant rejection with a positive behavior test. These are sample unsupported modes, not an exhaustive compatibility statement.
* `--extended` additionally requires real PIC TLS relocations, a multi-thread, dlopen TLS oracle from the existing suite in both compiler directions, a handwritten .S function with functional output and readable CFI/FDE rules, and ordinary C compiled with `-g -fasynchronous-unwind-tables`. The latter links both PIE and fixed-address executables, verifies that the live unwind visits both AIRcc frames, checks ELF unwind headers, and compares decoded FDE rows and every instruction’s `addr2line` location in both functions against the GNU-as objects built from the same AIRcc emission. The comparison is semantic, not a byte-for-byte line table comparison.
* `--disabled-aircc /path/to/feature-off/aircc` checks that explicitly requesting the feature in that build fails without invoking an assembler. Ordinary compilation in a feature-off build is not an IAS test.
* `--external-control --extended` is a calibration run on the original AIRcc with its normal external assembler. Passing calibration does **not** show that any integrated route works.

The fixture does not establish support for all DWARF, arbitrary GAS directives or encodings, target features other than x86-64 ELF, `-g` on raw assembly, or all GNU assembler flags. A rejection is not approval for an implicit assembler fallback.

The separate inline placement probe activates the frontend's final span-verification path using `nop; .p2align 3,,1; nop`. This gate requires a working executable, no external assembler invocation, and success of the same placement verifier used by the native frontend.
