# Integrated assembler for AIRcc

On native x86-64 ELF, `aircc` uses AIR's internal assembler by default.
Ordinary C `-c` is handed to the frontend once with `--emit-air-obj`, which
writes an ELF relocatable object directly (the same assembler also measures
inline-assembly sizes and relocations). `-fno-integrated-as` selects the
external path. Raw `.s`/`.S` input still goes through the assembler text
parser, and constructs outside its subset fall back to GNU `as` with a note
under `-v`; `-fintegrated-as` makes such input a hard error instead. The
external path also remains for `-g` (GNU as synthesizes DWARF function
records the integrated writer does not), `-m16`, assembler pass-through
flags, non-x86 targets, and an explicit `--air-as=`. Configure with
`-DAIR_C23_DEFAULT_INTEGRATED_AS=OFF` to restore the external default.

AIR already encodes normal compiler-generated x86-64 instructions. The
integrated assembler reads those bytes, resolves symbols, and writes
ordinary ELF relocatable objects; textual instructions still present in
assembly have a separate encoder. The integrated assembler is not a
linker. A supported hosted link can use the regular GCC link driver; the
resulting objects are also usable by Clang and system linkers. This does
not imply compatibility between GCC GIMPLE, LLVM bitcode, and AIR's LTO
representation.

The scope is native x86-64 ELF, not arbitrary GAS syntax, 32-bit or
16-bit assembly, or arbitrary assembler options. With an explicitly
selected integrated assembler AIRcc rejects raw-assembly debug generation
and assembler pass-through flags. Unsupported instructions and directives
are errors in that mode; debug, ELF metadata and relocation directives
must not be discarded silently. `-S` still writes textual assembly, and
its inline-assembly measurement uses the external assembler because the
text is assembled outside AIRcc.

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
