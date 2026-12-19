# Link-time optimization in AIRcc

## Available now: experimental source-to-executable LTO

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
ABI/ISA on participating definitions. `-flto=thin` and `-flto=full` are not
recognized. Ordinary non-LTO ELF compilation and linking, including native
objects from other compilers, are unchanged.

Run `ctest --test-dir build-c23 -R '^air_c23_native_lto$' --output-on-failure`
from the source tree to exercise the shipped mode. The test verifies cross-file
call elimination, runtime parity, separate statics, exported symbols, ELF
visibility, mixed-toolchain ordinary links, and error handling for unsupported
inputs and missing, modified, or malformed summaries.

## Roadmap: Thin and Full LTO (not implemented)

1. **Persistent per-TU artifacts.** Design a versioned, independently
   validated AIR IR object format suitable for separate compilation, with
   explicit target/data layout, ABI and calling convention, target features,
   semantic flags, symbol/linkage metadata, and compatibility checks. Keep
   each TU's private symbols distinct. Reject missing, corrupt, or
   incompatible LTO data rather than relying on the diagnostic CIR dump or
   silently dropping a compilation unit.
2. **Linker resolution.** Consume the final linker's symbol decisions before
   importing, internalizing, or discarding anything. Cover archive member
   selection and ordering, strong/weak/common symbols, aliases and section
   groups, visibility and interposition, symbol roots, and references to
   and from ordinary native ELF objects. Leave native objects opaque, and
   preserve their regular resolution behavior. Negotiate or explicitly
   reject unsupported linker/ABI modes.
3. **Thin LTO.** Build a link-wide summary index and import only profitable
   eligible bodies into separate TUs. Compile the resulting TUs in parallel
   and cache the native outputs using keys that include the relevant IR,
   resolution/import decisions, compiler/target versions, and options.
   Benchmark cold and warm or incremental links separately.
4. **Full LTO.** After the same resolution step, merge the selected AIR IR
   modules while preserving TU-local identity and externally observable
   linkage. Run whole-program passes such as cross-module inlining and
   dead-code elimination only with proven resolution and visibility, then
   emit native objects for the system link.
5. **Release gates and policy.** Keep both modes opt-in while establishing
   runtime and ELF parity with non-LTO builds, checking that targeted calls
   actually optimize, and testing archive order, mixed native objects,
   ABI/target mismatches, interposition, TLS, and malformed artifacts.
   Require repeatable output and cache invalidation tests, plus measurements
   of runtime, code size, link time, and peak memory on real workloads.
   Preserve the default non-LTO path unless separately changed.
