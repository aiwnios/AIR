# GNU inline assembly immediate arguments

A function's parameters are runtime values when lowering its out-of-line
body. An optimizer cannot make an asm `"i"` input a constant after that
body has already been selected for emission. A direct call to an explicitly
`always_inline` static inline function can, however, prove the parameter to
be an immediate before the C AST is converted to typed CIR.

The current proof covers one entry extended asm, preceded only by
uninitialized fixed locals. It permits a single straight-line return or
an asm goto whose local targets all directly return a pure expression.
The fallthrough can return explicitly or reach the first label. The
specialized asm's selector dispatches to fresh CIR blocks for that call;
no original labels or allocator state escape between call sites.

The proof substitutes constant parameter values into pure typed expressions
for exact `"i"` or `"n"` operands, without changing their original C
promotions, pointer scaling, or object identity. `"n"` requires an integer
constant expression; `"i"` also accepts a proven static symbol and addend.
The native asm planner still validates and emits these operands. Other calls,
variadic or externally visible functions, and general inlining are outside
this rule. Code and symbols reached via other calls or address-taking still
pass through normal lowering and diagnose unmet constraints.

Each runtime argument is still evaluated once and bound to its own
parameter object. An argument consumed exclusively as an immediate need
not be materialized. It is also not needed if a direct write-only register
output replaces the parameter before its next runtime read. Read/write
outputs, memory operands and other runtime inputs keep the value. This is
important for x86 early boot: forming an unused absolute address would
defeat a wrapper intended to obtain the actual address using RIP-relative
LEA.

A narrowly scoped alias proof also supports an automatic pointer declared
in the function entry's unconditional declaration prefix with a static
address initializer. Every reference must feed a proven immediate-only
call, with no mutation, address escape, or other runtime use. Sections of
the AST hidden in VLA bounds, statement expressions, or other asm operand
lists are checked as well. Any unsupported use preserves the ordinary
object and initializer.

`air_c23_native_gnu_inline_immediate` checks native O0/O2 execution,
once-only nonconstant arguments, write/read-write output semantics,
exactly two PC-relative symbol-plus-addend ELF relocations with no absolute
ones, and rejection of dynamic, mutable, escaped and indirect cases.
GCC is a separate O2 oracle: unlike this bounded native lowering, GCC
does not propagate the fixture's immediates at O0.


`air_c23_native_gnu_asm_goto_immediate` covers both explicit and implicit
fallthrough, both taken labels, independent runtime arguments evaluated
once, shifted bit masks, indexed static-symbol relocations and a
side-section containing the specialized numeric immediates. GCC and native
both reject the dynamic-argument control.

For separately authored assembly, reachability preserves concrete symbol
spellings and references in typed operands. A whole-token GAS macro
parameter can take its name from a visible argument list and is not itself
a reason to preserve every static inline. Unknown substitutions, token
synthesis, and constructs whose inputs are not visible in the template
still retain conservative reachability. Use `__attribute__((used))` when
assembly is the only reference to a C definition and GCC compatibility is
needed.
