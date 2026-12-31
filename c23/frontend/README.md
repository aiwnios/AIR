# AIR C frontend

This original frontend owns source tokenization, preprocessing, parsing and
C semantic analysis. `emit_cir.c` lowers the typed AST to the independent C IR
specified in `cir.h`. `cir_air.c` lowers CIR to the AIR C API, which emits
native machine code. The backend does not consume C AST nodes.

Expression parsing keeps its private helpers in one translation unit.
`expr_atomic.inc` handles atomic builtins, `expr_builtins.inc` handles the
other builtin dispatch and argument checks, `expr_constant.inc` evaluates
constant expressions, and `expr_initializer.inc` lowers initializer trees.
Likewise, `cir_verify.inc` and `cir_dump.inc` separate CIR validation and
text output from construction in `cir.c`. These are private implementation
fragments, not new public interfaces or separately compiled translation units.

The preprocessor shares its token and macro state in `pp.c`; header/resource
lookup, conditional-expression evaluation and directive processing live in
`pp_headers.inc`, `pp_condition.inc`, and `pp_directives.inc`. The type parser
separates declarator shapes, compatibility checks, and tag definitions into
`types_declarator.inc`, `types_compatible.inc`, and `types_tags.inc`.

`pp_predefines.inc` keeps target configuration and command-line macro setup
separate from per-translation-unit processing and cleanup. `parser.c` keeps
parser state and bindings, while `parser_declarations.inc` and
`parser_statements.inc` handle syntax and semantics. CIR specialization and
inlining each have separate analysis, transformation and orchestration
fragments. They share the mechanical block splicing and branch/switch target
remapping in `cir_cfg_edit.inc`; graph legality remains in the owning pass.

AST-to-CIR lowering keeps the module entry point and common instruction
helpers in `emit_cir.c`. Separate private modules own variable homes and
lexical frames, call/ABI lowering, initializer lowering, dead-block cleanup
and source facts. Expression lowering keeps the main opcode dispatch in
`emit_cir_expr.inc`, with lvalue storage, arithmetic/complex/posit helpers and
conditional expression optimizations in separate fragments. Typed and uniform
call argument tables use the same CIR allocation contract in sanitizer, x87
legalization and expression lowering.

See [the compiler guide](../../docs/c23.md) for commands, scope and
qualification. External C compilers are references in tests, not frontend
dependencies.


On Linux x86-64, a target-specific legalization pass preserves 80-bit C
`long double` before AIR lowering. The public typed CIR dump still contains
`f80` values. Legalization represents those values with individually owned
16-byte homes and copies the 10-byte numeric payload. Small generated x87
helpers implement arithmetic, comparisons, and conversions without a host C
compiler or another intermediate representation. The common SysV lowering
uses 16-byte-aligned stack objects for extended arguments, alongside the
ordinary argument classifiers. AIR's x86-64 backend transfers extended return
values to and from ST0 at the machine call/return itself. This allows extended
values in signatures that also use variadics, register-pair integers, or
register/stack aggregate arguments and results. The [SysV psABI][sysv]
classifies small aggregates containing extended values per eightbyte: a
complete X87/X87UP pair returns in ST0, an unmatched X87UP forces MEMORY, and
two INTEGER lanes can override both x87 classes in a union.
Atomic extended loads/stores
are not silently lowered to ordinary accesses.


[sysv]: https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex


Thread-local objects are accessed using the [ELF general-dynamic sequence][tls]
by default, including declarations imported from other translation units or
shared libraries. Its 16-byte instruction sequence and TLSGD/PLT32 relocations
allow the system linker to relax accesses in executables while shared libraries
retain dynamically allocated TLS. The compiler does not assume a process-wide
address, a fixed offset from FS, or that a module was present when threads were
created. This default works with PIE and non-PIE because their linkers select the
appropriate final sequence; the freestanding kernel code model rejects TLS.

[tls]: https://www.uclibc.org/docs/tls.pdf#page=22

GNU `weak` and `alias` declarations reach ELF rather than being treated as
parser annotations. A strong definition in another translation unit can
override a weak function, object, or alias. An undefined weak reference can
link without a definition. Aliases have their own binding but share their local
target's ELF type, section, address, and size, including TLS. They do not
allocate storage or adapt a calling convention. An alias names an assembler
symbol (possibly renamed with an explicit `asm` name), and its target must
be defined in the same translation unit. Alias chains resolve to the original
definition even when an intermediate alias is weak and is later overridden.
GNU `weakref` is not supported.

### Native debug information

`aircc -g` emits ELF DWARF function and line metadata for C code through
the GNU assembler. Positions come from final x86-64 instruction offsets
and retain original source files (including included headers and logical
`#line` locations). `-g0` disables emission; machine code is unchanged.
The assembler produces the compilation-unit and function descriptors.
C type graphs, local-variable locations, and inline-call stacks are not
yet emitted.
