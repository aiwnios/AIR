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
AIRC23_INCLUDE="$PWD/tools/c23/frontend/include" \
AIR_C23_FRONTEND=/path/to/airc23-fe python3 tests/c23/frontend/attributes_test.py
ctest --test-dir build -R 'air_c23_(native_lexical|pp_.*)' --output-on-failure
```

Only C23 and GNU modes accept standard attribute syntax; the standalone
semantic test also checks rejection in strict C17. Existing GNU layout
attributes are independent of these warnings. This patch does not implement
`fallthrough`, `noreturn`, `unsequenced`, or `reproducible` semantics.
