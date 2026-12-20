# Link-time optimization in AIRcc

## Legacy bounded source-to-executable LTO

Pass `-flto` with `-O2` or `-O3` and 2–32 C source files in one invocation to
build a hosted Linux x86-64 SysV executable. Use the default ABI or specify
`-mabi=sysv`. The admitted link flags are `-lm`, `-ldl`, `-pthread`, `-pie`,
and `-no-pie`. LTO is off by default; a later `-fno-lto` cancels `-flto`.

After [building AIRcc](c23.md#build-and-inspect), run this example in a scratch
directory with `AIRCC` set to the absolute path of the built `aircc`:

```sh
cat > main.c <<'C'
unsigned step(unsigned);
int main(void) { return step(5) != 66; }
C
cat > step.c <<'C'
unsigned step(unsigned x) { return x * 13 + 1; }
C
"$AIRCC" -O2 main.c step.c -o ordinary
"$AIRCC" -O2 -flto main.c step.c -o optimized
./ordinary && ./optimized
objdump -d --disassemble=main ordinary
objdump -d --disassemble=main optimized
```

Both programs exit successfully. The ordinary `main` calls `step`; the
optimized `main` does not. The standalone `step` definition is still present.

AIR preprocesses, parses, and lowers each translation unit separately. It
exchanges temporary, versioned CIR recipes for eligible direct calls, then
emits separate native ELF objects. GNU as assembles AIR's output; the
system GCC driver only supplies the native link, startup objects, and system
libraries. It doesn't compile the C sources or do the cross-file optimization.
`--emit-cir` remains a diagnostic dump, not an LTO input or interchange format.

A call is eligible only when AIR finds a unique strong definition among the
participating files, matches the scalar integer signature and ABI, and can
represent the body as a bounded straight-line recipe. Non-default ELF
visibility, reserved linker symbols, and applicable no-inlining attributes
block rewriting. AIR does not merge translation units, remove definitions,
or substitute function addresses. Ineligible calls keep their ordinary
lowering. This can help hot calls to small scalar helpers; it does not
guarantee faster binaries or builds, and the extra frontend pass costs time.

**Not supported in this mode:** separate compilation with `-c -flto`,
preprocessed or assembly inputs, prebuilt `.o` files, archives, shared or
relocatable links, arbitrary linker options or linker scripts, custom assembler/linker
or runtime selection, native debug information, dependency generation, weak
symbols, aliases, raw assembly, explicit code/data sections, and alternate
ABI/ISA on participating definitions. The explicit modes below are separate.
Ordinary non-LTO ELF compilation and linking are unchanged.

Run `ctest --test-dir build-c23 -R '^air_c23_native_lto$' --output-on-failure`
from the source tree to exercise the shipped mode. The test verifies cross-file
call elimination, runtime parity, separate statics, exported symbols, ELF
visibility, mixed-toolchain ordinary links, and error handling for unsupported
inputs and missing, modified, or malformed summaries.

## Indexed Thin and merged Full mode

Use `-flto=thin` or `-flto=full` with `-O2` or `-O3` for direct,
hosted Linux x86-64 SysV executable links from 2–32 C source files.
`-fno-lto` cancels the last selected AIR mode.

- Thin uses a link-wide index to project only each unit's eligible recipes.
  Each unit emits its own ELF object. The index does not import arbitrary
  CIR bodies. A validated, private cache API is covered by tests, but AIRcc
  does not enable persistent cache reuse yet.
- Full lowers units independently, namespaces private symbols, and merges
  CIR before emitting one ELF object. It can import eligible leaf CIR
  bodies, including bodies with global memory operations. The merger
  rejects unsupported link semantics rather than treating every C input
  as safe. For instance, weak resolution, opaque assembly, explicit
  sections and some visibility interactions still require native linking.

For separate compilation, the same versioned AIR CIR format can be consumed
by either mode:

```sh
aircc -O2 -flto=full -c main.c -o main.o
aircc -O2 -flto=thin -c step.c -o step.o
aircc -O2 -flto=full main.o step.o -o full
aircc -O2 -flto=thin main.o step.o -o thin
gcc main.o step.o -o native-fallback
```

The version-1 artifact carries complete CIR for supported scalar integer
and pointer single-block SysV functions and supported global data and
relocations. A unit containing a non-representable function or construct
is rejected as a whole; source-to-executable Full may handle broader
function bodies than the on-disk format. AIRcc needs `objcopy` to append
the non-allocatable, excluded `.air.full.cir` section. GCC and Clang can
link the native ELF portion without AIR-specific tools; that does not
perform AIR cross-object optimization. AIR's optimizing object path
currently requires all direct inputs to be AIR LTO objects, not arbitrary
ELF objects, archives, shared inputs, or foreign IR. It never silently
uses an unrelated native fallback when explicitly asked to optimize.

For GCC's GIMPLE plugin and Clang's LLVM Full/ThinLTO, see
[linking native AIR objects with vendor LTO](c23-foreign-lto.md).
The vendor can optimize across its own IR objects but not through AIR
machine code, and AIR does not attempt to convert foreign IR dialects.

## Remaining work

- Extend the persistent CIR format to wider types and control-flow graphs.
- Consume actual linker symbol resolution decisions before admitting archive
  work, mixed AIR/native inputs to AIR optimization, and shared libraries.
- Extend Thin import coverage and connect a hermetic backend cache with
  toolchain identity, all effective options and exact module inputs.
- Add broader project benchmarks and measure cold and warm links, object
  size, peak memory, and resulting program runtime independently.
