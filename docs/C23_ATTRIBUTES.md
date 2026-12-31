# C23 declaration attribute diagnostics

AIR implements the declaration semantics of `[[nodiscard]]`,
`[[deprecated]]`, and `[[maybe_unused]]`, following
[WG14 N3220 §6.7.13.3–5](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3220.pdf#page=157).
The double-underscore spellings behave identically. These three return
`202311L` numerically in `__has_c_attribute`; unrelated standard spellings
whose semantics are not implemented continue to return zero.

* The attribute parsing uses declarator positions, not just spelling. A
  suffix directly after an identifier marks the declaration; a suffix after
  the function or array type does not. A standard attribute in a foreign
  vendor namespace is not recognized as AIR's declaration attribute.
* Declaration metadata is kept on the entity, outside type compatibility
  and run-time lowering. All declarators share specifier attributes, but
  an attribute on one declarator does not leak to its siblings. Redeclarations
  keep the earlier mark and preserve its diagnostic reason.
* `nodiscard` marks a function declaration or the definition of a record or
  enum return type. Calls remember the declaration visible when parsed. AIR
  diagnoses standalone calls, discarded comma operands, and discarded
  conditional arms. A direct `(void)` cast explicitly accepts the result;
  unevaluated `sizeof` and discarded associations from `_Generic` are absent
  from the warning walk. The left operand of comma is independently discarded,
  even when the enclosing comma expression is explicitly cast to void.
* `deprecated` warns when a marked name is used. It covers ordinary variables,
  functions, typedefs, explicitly named tags, member selection, initializer
  designators, and enumerators. Any reason is displayed as the literal spelling,
  preserving escapes and adjacent quoted fragments.
* `maybe_unused` marks permitted entities. The implemented unused diagnostics
  cover unreferenced local objects, file-static objects, parameters, and labels.
  The mark suppresses those diagnostics; it does not change linkage, storage,
  code generation, or the result of `sizeof`.

The optional `-Wunused-variable`, `-Wunused-parameter` and `-Wunused-label`
enable those diagnostics; `-Wall` enables variable/label and `-Wextra`
enables parameter checks. `-Wunused-result` and `-Wdeprecated-declarations`
are on by default. The matching `-Wno-…` options disable only that category;
`-Werror` promotes enabled diagnostics. These policies are not a claim of
every GCC/Clang warning-group behavior. Unused functions/typedefs and
unused-but-set diagnostics are not implemented by this patch.

Run:

```sh
AIRC23_INCLUDE="$PWD/c23/frontend/include" \
AIR_C23_FRONTEND=/path/to/airc23-fe python3 tests/c23/frontend/attributes_test.py
ctest --test-dir build -R 'air_c23_(native_lexical|pp_.*)' --output-on-failure
```

Only C23 and GNU modes accept standard attribute syntax; the standalone
semantic test also checks rejection in strict C17. Existing GNU layout
attributes are independent of these warnings. This patch does not implement
`fallthrough`, `noreturn`, `unsequenced`, or `reproducible` semantics.

### Required tail transfers on native x86-64 SysV

A standalone `__attribute__((musttail))`, `[[gnu::musttail]]`, or
`[[clang::musttail]]` immediately before `return f(...);` requires a
tail transfer. This is separate from advisory `-foptimize-sibling-calls`:
a supported annotated edge remains a jump at `-O0` and under
`-fno-optimize-sibling-calls`. Unsupported edges produce a diagnostic
instead of an ordinary call and return.

The source-AOT implementation requires matching calling conventions and nonvariadic prototypes,
at most six integer/pointer parameters, and a void, integer, or pointer result.
Both direct and function-pointer targets work. Other targets, unimplemented calling
conventions, unwinding instrumentation, dynamic or inspected frames, pending
cleanups, and aggregate/floating signatures are not covered. The caller's
automatic objects do not outlive the transfer. The frame check is conservative:
exporting a frame-derived pointer can reject the function. Earlier ordinary calls may
use addresses of locals as out-parameters while the caller frame is still alive.


`__attribute__((preserve_none))` is a distinct, typed AMD64 calling
convention. AIR accepts the shared GCC/Clang subset: zero through six
integer/pointer arguments in R12, R13, R14, R15, RDI, RSI order and an
integer/pointer result in RAX, or void. The convention belongs to the function
type, including function pointers. The caller cannot rely on the usual SysV
nonvolatile integer registers surviving a foreign preserve_none implementation.
A normal SysV-to-preserve_none call therefore preserves those registers; a
same-convention mandatory transfer does not create another return address.
Seven-argument, floating/aggregate and variadic prototypes are rejected, not
silently treated as SysV. GCC and Clang assign argument seven differently;
do not infer full interoperability from the supported subset.

At native x86-64 SysV `-O3`, checked scalar `preserve_none` handlers can
use the usual private-local promotion and fixed-frame rematerialization proofs
even with `-g`. The real debug-line and prologue paths stay enabled; the pass
does not invent variable location records. It rejects unsupported control or
memory effects and honors `--no-air-scoped-mem2reg`. Disable only this
debug-mode extension with `--no-air-tail-handler-homes`.

In the same handler scope, a literal `do { body; } while (0)` may lower
as a single execution of its original lexical body rather than creating
extra CFG joins. A side-effecting condition, statement expression, labels,
control exits, inline asm or variably modified declaration prevents this
simplification. Use `--no-air-tail-once-blocks` to retain the old layout.
Neither optimization changes mandatory tail-call semantics.

`--air-tail-word-forward` also applies only to bounded optimized scalar
handlers. It forwards unsigned byte reads at constant offsets from the last
full integer write to a private 2-, 4- or 8-byte local in the **same block**
on little-endian x86-64. All pointer uses are checked for the entire function.
Unknown offsets, escaping addresses, volatile/atomic access, partial writes,
and a load lacking a dominating full write in its block all veto the candidate.
Disable it with `--no-air-tail-word-forward`.

For a debug handler that passes those proofs, the eight-byte reservation used
by native C to force an RBP chain need not block private entry-local promotion.
The reservation and the physical frame remain. The compiler does not grant
ordinary-SysV aggregate or incoming-register permissions to the handler.
Use `--no-air-tail-framed-locals` to veto just this case.

### ELF translation-unit visibility defaults

`aircc -fvisibility={default,hidden,internal,protected}` selects the
visibility of externally linked function and object **definitions** in
this translation unit, including tentative object definitions and aliases.
The last option wins. Explicit visibility attributes on any redeclaration
override the flag; `static` symbols retain local binding and ordinary
`extern`-only declarations (including inline-only definitions) are not
implicitly hidden. This matches the relevant GCC C behavior: external
library imports keep their interposition and weak-undefined semantics,
while explicit hidden cross-TU declarations can bind within the linked
image. Headers that export a shared-library API should mark the API with
`__attribute__((visibility("default")))` even in a hidden-default build.

The frontend stores effective visibility in the existing CIR symbol records,
not the source attribute set, so declaration attribute queries still describe
only the source declaration. ELF assembly and the integrated assembler reuse
those records for symbol visibility and for the pre-existing local address
and TLS proofs; PIC shared libraries use the ordinary dynamic TLS model.
Non-default visibility is rejected for non-ELF code generation. This does
not implement `#pragma GCC visibility` or change the advertised GNU version.

See `tests/c23/elf_default_visibility.py` for GCC symbol-table comparison,
PIE/shared-library linking, dynamic export/interposition and TLS checks.
