# Experimental integrated assembler for AIRcc

`aircc -fintegrated-as -c main.c -o main.o` selects AIR's internal
Linux x86-64 ELF assembler. It also selects the internal assembler for
inline-assembly size and relocation measurement. An unsupported input
fails rather than invoking an external assembler. `-fno-integrated-as`
selects the existing external path, which remains the stock default while
compatibility is expanded. To select the internal assembler by default in
your own build, configure with `-DAIR_C23_DEFAULT_INTEGRATED_AS=ON`.

AIR already encodes normal compiler-generated x86-64 instructions. The
integrated assembler reads those bytes, resolves symbols, and writes
ordinary ELF relocatable objects; textual instructions still present in
assembly have a separate encoder. The integrated assembler is not a
linker. A supported hosted link can use the regular GCC link driver; the
resulting objects are also usable by Clang and system linkers. This does
not imply compatibility between GCC GIMPLE, LLVM bitcode, and AIR's LTO
representation.

The initial scope is native x86-64 ELF, not arbitrary GAS syntax, 32-bit
or 16-bit assembly, or arbitrary assembler options. In this mode AIRcc
rejects raw-assembly debug generation and assembler pass-through flags.
Unsupported instructions and directives are errors; debug, ELF metadata
and relocation directives must not be discarded silently. `-S` still
writes textual assembly.

Supported compiler-generated metadata includes common `.cfi_*` rules
in `.eh_frame` and numbered `.file` / `.loc` directives for DWARF source
line mappings. These give unwinding and address-to-line results, not
type or local-variable debug descriptions. Handwritten assembly with
personality routines, arbitrary CFI escapes, or unsupported view syntax
still requires an explicitly selected external assembler.

Run the scope checks with `ctest -R '^air_c23_ias'`. The integrated
driver checks poison the external assembler and audit child executions
when tracing is available. The interoperability checks cover ELF input
alongside GCC and Clang plugin archives, including archive ordering;
neither foreign compiler imports AIR IR.
