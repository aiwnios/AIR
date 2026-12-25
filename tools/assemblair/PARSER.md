# AIRcc native assembler input

The parser handles the x86-64 ELF assembly emitted by AIRcc, not the entire GNU assembler language. It tracks section offsets and symbol binding on a single input pass; after the last line it resolves aliases, same-section differences, and forward branches before it writes the object. Explicit `.reloc` entries are retained, including the compiler's ELF TLS and PLT relocations. Undefined references remain linker-visible. An assembler diagnostic includes the input name and line. The internal path does not invoke GNU as behind the caller's back.

Supported forms include compiler byte runs; integer data through 64 bits; quoted ELF names; local, weak and global definitions; aliases to defined symbols (unreferenced aliases to external undefined names are omitted, as in GNU as); symbol type, size and visibility; NOBITS storage; named sections with ordinary, TLS, merge/string or retain flags; alignments; push/pop section; and repeated decimal numeric labels. A branch to a local label may use a longer encoding than GNU as. Executable-section padding uses valid NOPs and is not guaranteed byte-identical to GNU's padding. The assembler retains named `.L` definitions on request for AIR's placement verifier. Input expressions are deliberately limited to integers and linear forms such as `target-subtract+addend`. Unresolved cross-section differences that cannot be represented by an ELF relocation fail explicitly. Inline measurement can retain a forward reference to a missing compiler string literal in a 32-bit PC-relative non-executable pushed side section. That object is not linked, and the final assembly still requires all local definitions.

Unwind directives are delegated to the CFI writer, not discarded. Supported frame rules produce an allocatable, eight-byte-aligned `.eh_frame` with code-section relocations. AIRcc's numbered `.file N "path"` and immediate `.loc N line column view -0` rows are passed to the DWARF writer. Other location/view attributes fail explicitly. GAS macros, repetition, section groups/COMDAT, arbitrary DWARF expressions and mixing manually authored frame data with generated unwind data are not supported here. Check `test_parser.py` for executable GNU-as comparisons and rejection cases.

## C asm ownership

The C parser retains authored `asm`/`__asm__` text and classifies GNU
constraints, clobbers and `asm goto` successors. CIR carries that text and
typed operands; it does not encode those instructions. The native CIR adapter
assigns homes, substitutes the GNU operands and measures the exact stream with
IAS or GNU as, including placement phases and permitted side-section
relocations. AIR uses the resulting sizes/bytes as opaque barriers during x86
layout. At an AOT raw relocation the driver emits the authored text at that
offset, so the final assembler can resolve its actual sections and symbols.
File-scope asm and separate `.s`/`.S` inputs are assembled as text rather than
as C expressions. The Linux native C23 CLI has no C JIT mode.

Compiler-owned fences and GNU nonlocal-jump sequences use typed native
fragment requests in AIR instead. The x86 backend emits their bytes using
the shared emitter and describes the final transfer's unwind boundary. No
assembler round trip or source text is needed for those fragments; this is
independent of which assembler handles user text and the final ELF object.

## Assembler host portability

The IAS API writes **x86-64 ELF64**, including when hosted on Windows. The
private wire constants do not depend on host `<elf.h>` or host struct layout.
Unix keeps the existing `getline` reader; Windows uses a counted binary
reader so NUL rejection and the final-line rules are the same. This is not
Windows COFF output, a Windows AIRcc port, or a new installed executable.

From the monorepo root, qualify the same assembler API in a Linux and
MinGW-built test wrapper (Wine runs the PE build):

```sh
ias=tools/assemblair
probe=tests/c23/rv64-abi/ias_cli.c
w=$(mktemp -d)
build_probe() {
  cc=$1
  out=$2
  shift 2
  "$cc" -std=gnu11 -O2 -Wall -Wextra -Werror "$@" "$probe" \
    "$ias/ias.c" "$ias/ias_elf.c" "$ias/ias_x64.c" "$ias/x64_encode.c" \
    "$ias/target_aarch64.c" "$ias/target_rv64.c" \
    "$ias/ias_cfi.c" "$ias/ias_dwarf.c" -o "$out"
}
build_probe gcc "$w/ias"
build_probe x86_64-w64-mingw32-gcc "$w/ias.exe" -static
python3 "$ias/tests/win64_interop.py" --native "$w/ias" --win64 "$w/ias.exe" \
  --out "$w/receipt"
```

The check compares full ELF bytes, inspects external PC32 relocations, TLS
and unwind records, and links/runs the Windows-produced ELF on Linux.
It also tests CRLF, a long input line, a final line without LF, and rejection
of embedded NUL without writing a partial object. Use `--baseline` to compare
a third native wrapper made from an earlier source revision.
