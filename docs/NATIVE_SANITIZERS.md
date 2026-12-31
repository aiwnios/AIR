# Native C sanitizer instrumentation (initial x86-64 ELF implementation)

AIRcc can instrument its own generated hosted x86-64 SysV C binaries rather than
only building the compiler with a host sanitizer. This is separate from the
CMake `AIR_SANITIZE` developer build option.

```
aircc -O2 -g -fsanitize=address source.c -o program
aircc -O2 -g -fsanitize=undefined -fno-sanitize-recover=all source.c -o program
aircc -O2 -fsanitize=address,undefined -c source.c -o source.o
aircc -fsanitize=address,undefined source.o -o program
```

The native driver uses the system GCC-compatible linker driver and its GNU
libasan version-8 runtime. The C compiler and its typed CIR emit the actual
checks; neither the compiler nor the user source is handed to GCC/Clang for
sanitizer code generation. AIR's `libaircc-sanitize.a` contains a small
un-instrumented runtime companion. It is pulled only for explicitly sanitized
links. Object-only builds must be linked with the corresponding sanitizer flags.
`-fno-sanitize=all` cancels instrumentation. ASan defines
`__SANITIZE_ADDRESS__=1` during preprocessing (subject to normal CLI -U/-D).
UBSan recovery is default-on;
`-fno-sanitize-recover=undefined` or `UBSAN_OPTIONS=halt_on_error=1` aborts after
reporting. ASan defaults to fatal access reports; `-fsanitize-recover=address`
selects libasan's recovery hooks (the ASan runtime also needs
`ASAN_OPTIONS=halt_on_error=0`). ThreadSanitizer is not implemented.

## Address checks

The typed native CIR emits sequenced checks before source memory effects,
including ordinary loads and stores, copies, vector memory and scalar atomic
accesses. Native libc allocator and memory-function interceptors come from
libasan. Size-aware hooks check the full access including unaligned accesses.
Fixed stack objects with potentially escaping addresses get stack frame headers,
redzones, partially addressable tail granules and normal-return cleanup. The
standard fake-stack hooks support stack-use-after-return when requested by
libasan. In structured functions, source declaration lifetime markers (including
loop exits and reentry) support stack-use-after-scope; disable them with
`-fno-sanitize-address-use-after-scope`. Dynamic alloca and VLA redzones use
libasan's dynamic stack hooks, with cleanup at actual selected restore floors
and returns. Ordinary defined globals get constructor/destructor registration;
physical redzone padding does not change public ELF `st_size`. Registration uses
local backing aliases rather than preemptible symbol addresses.

## Undefined behavior checks

The initial native UBSan companion reports source file/line/column and emits
checks at the typed source-to-CIR conversion points. It covers:

- signed integer add/subtract/multiply/negation overflow up to 64 bits, except
  operations explicitly defined by `-fwrapv`;
- integer division/remainder by zero, signed minimum divided by -1;
- shift exponent range (before narrowing), signed negative/overflowing left shift;
- null object access and source lvalue alignment, including packed members;
- fixed array bounds, honoring the GNU trailing-array convention and
  `-fstrict-flex-arrays=3`;
- non-positive VLA bounds and variable-size multiplication overflow;
- invalid `_Bool` representation (one read, including volatile);
- float/double to integer conversion range up to 64-bit destinations;
- executed source `__builtin_unreachable()` (always fatal).

These are compiler-inserted checks, not a complete implementation of GCC/Clang's
libubsan handler ABI. The runtime can report and continue, but the original
operation may still trap or fault when its execution is undefined.

## Current limits

This is an initial implementation, not a claim of full GCC/Clang sanitizer
coverage. No TSan/MSan, non-SysV default ABI, cross-target, HolyC/JIT,
WASM/LLVM/LTO, freestanding or
static ASan support. Compiler-generated x86 segment loads/stores and arbitrary
inline assembly aren't instrumented. TLS, weak and custom-section globals are
not registered; nonlocal-jump/musttail functions conservatively omit stack
redzones when clean lifetime management cannot be proven. Scope poisoning is
conservative for functions with arbitrary labels/switch entries or nested
functions. Fake stack falls back to real stack beyond libasan's maximum class.
No per-function no_sanitize attribute or per-UB-subcategory driver option yet;
UBSan does not cover every pointer/object-size, enum, wide integer or extended
floating-point conversion case. Normal C signed narrow increment semantics and
GNU flexible trailing arrays must not produce false positives. Do not equate
these checks with full memory safety or full standards conformance.

## Regression gate

`ctest -R '^air_c23_native_sanitizers$' --output-on-failure` exercises positive
programs and isolated diagnostic probes at O0/O2/O3, fixed/global/dynamic stack
and heap diagnostics, typed UB, recovery, packed/aligned access, strict-flex
behavior, object linking, feature predefines, ABI rejection and disabling sanitizer flags. Requires system libasan;
reports an explicit skip if unavailable.
