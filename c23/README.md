# AIRcc native C23 compiler

This is AIRcc's canonical source module. `native_driver.c` owns the native
`aircc` entry point and delegates C compilation to `airc23-fe` in
[`frontend/`](frontend). The frontend owns preprocessing, C23 semantics,
typed CIR, and CIR-to-AIR lowering. AIR machine backends remain shared in
[`../src/`](../src).

The driver uses the native integrated assembler or GNU as, according to its
existing options, and routes linking through the selected host linker driver.
[`../tools/assemblair/`](../tools/assemblair) is the unified assembler source
used by AIRcc, the standalone Assemblair tool, and the HolyC native ELF writer.

For the root native build, `aircc -std=holyc --jit` selects the paired
Aiwnios HolyC compiler and runs its matched HCRT directly.
A standalone build does not provide that companion. Installation still
places `aircc` in the binary directory and its C frontend, bundled headers,
and Posit runtime archive in the AIRcc libexec directory.

See the [AIRcc guide](../docs/c23.md) for building and supported C features.

For the optional x86-64 Linux userspace support archive, see [freestanding memory and string builtins](../runtime/mem/freestanding/README.md).

See [explicit precompiled headers](../docs/aircc-precompiled-headers.md) for the opt-in Linux preprocessing-prefix format.
