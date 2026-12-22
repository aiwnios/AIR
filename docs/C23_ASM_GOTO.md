# Native extended asm goto (x86-64)

The C frontend passes the evaluated operands and GNU label spellings into
CIR. Each assembly exit selects a private ordinal: zero for fallthrough,
then one per listed C label. A label reference in assembly targets a
fragment-local stub, not a jump over generated code. Every stub rejoins one
register restoration and output writeback path. Explicit CIR edges then
dispatch to the actual labels and unwind any exited VLA lifetimes. The AIR
backend sees those edges as ordinary, schedulable CFG blocks.

Both named and numbered references are supported. Numbered references count
each `+` operand twice; its implicit input aliases the same physical operand.
Extended assembly can use the currently supported native register/memory/
constant operands, register clobbers, ties, and early-clobber constraints.
Register outputs are made available on all exits. A write-only output still
has to be defined by the assembly on every path that uses it, as in
[GCC's extended asm contract](https://gcc.gnu.org/onlinedocs/gcc/Extended-Asm.html).

Run the differential gate with production `aircc`:
```sh
sh tests/c23/asm-goto/run.sh build-c23/aircc gcc
sh tests/c23/asm-goto/run.sh build-c23/aircc clang
```

The test covers conditional and backward edges, multiple successors, GNU local
labels with identical spellings in two scopes, tied inputs, read/write memory
and register outputs, early-clobber/fixed registers, and VLA stack restoration.
GNU-reference builds run the same fixture. A native CI run uses a 256 KiB
stack to make accidental cumulative allocation fail.

The exact `CC_HAS_ASM_GOTO_OUTPUT` and `CC_HAS_ASM_GOTO_TIED_OUTPUT` source
snippets from [Linux v6.12 init/Kconfig:104–112](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/init/Kconfig#L104-L112)
are compile probes. The second snippet contains data and is not executable.
The separate runtime fixture uses equivalent same-section data, skipped by
an in-assembly branch.

This is not yet general kernel inline-assembly compatibility. Multi-section
asm, cross-section/extern relocations inside asm, special kernel operand
forms and alternatives, jump-label, or exception-table metadata still
require separate native support. Unsupported directives fail; the build
does not patch kernel probes or claim a Linux boot.

## Computed goto and register-only calls

For GNU C's separate labels-as-values extension (`&&label` and `goto *addr`),
AIRcc can publish an ELF symbol at an exact machine-code offset. On x86-64
these compiler-owned labels have a distinct zero-byte fragment kind. They
still form local scheduling barriers and publish the same fixups in order,
but don't disable the existing parallel register move setup for ordinary
calls elsewhere in the function. Authored assembly, including an empty
`asm volatile` with clobbers, still vetoes that setup; the restrictions on
pins, variadic calls, stack/FP arguments, and special returns are unchanged.

The native `air_c23_x64_label_calls` CTest executes a computed-goto dispatch
with direct and indirect calls, eight-argument calls, a live value and
volatile memory. For an exact object comparison against a compiler built
before this change, run:

```sh
python3 tests/c23/test_x64_label_calls.py \
  --cc build/aircc --baseline baseline/aircc
```
