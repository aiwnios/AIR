# AIRbrush (`airfmt`)

AIRbrush is an opinionated C formatter for AIR's own source tree. It is built
with the native C23 tools, not with a second grammar or an external compiler.

```sh
cmake --build build --target airfmt
build/airfmt foo.c             # stdout: inspect a proposed edit
build/airfmt --check foo.c     # 0 unchanged, 1 needs formatting
build/airfmt --write foo.c     # atomic replacement of a regular file
build/airfmt --semantic -Iinclude -DMY_CONFIG=1 foo.c
build/airfmt --tokens foo.c
build/airfmt --semantic-tokens foo.c > tokens.jsonl
build/airfmt --duplicates -Iinclude src1.c src2.c
build/airfmt --duplicates --min-tokens 16 foo.c
build/airfmt --duplicates-renamed -Iinclude src1.c src2.c
```

The fixed style starts with two-space indentation, same-line opening braces,
statement boundaries, normalized whitespace where unambiguous, multiline
record members, packed initializer rows and enums, and a soft 80-column
budget. The width planner breaks at commas or meaningful operators, aligns
short argument continuations under the opening parenthesis and otherwise uses
four additional spaces. Long flat arrays pack many elements per row rather
than using one line per element; explicit blank groups, comments, designated
entries with intentional line breaks and existing nested row boundaries stay
intact. With semantic mode, control bodies (including nested loops and dangling
else), switch cases and ordinary labels are indented from actual parser scopes.
A single simple statement may omit braces; a control statement used as another
control statement's unbraced body must be enclosed in braces. Existing braces
are never removed, and conventional `else if` chains remain unchanged. There is
deliberately no configuration language. It preserves intentional line breaks
(up to two except protected trivia), comments, raw literal spellings, and preprocessor logical lines. Potential macro argument
interiors remain opaque in the default mode: stringification can observe
whitespace. The historical Aiwnios `.clang-format` at `db6d2fa` (2024-12-29)
and `a3734b2` (2025-06-05) uses LLVM style, two spaces, no tabs, no single-line
functions, consecutive macro alignment and `IndentPPDirectives: AfterHash`.
The 2024 change `0333d688` removed consecutive assignment alignment; no blanket
local-variable alignment is enforced here. We preserve the vendor-sensitive
include order rather than automatically sorting it. Following that history,
preprocessor nesting is indented after the hash, consecutive simple macro
headers align their replacement list, existing includes stay in order, and
spliced directives and replacement interiors stay exact. Semantic view aligns
case labels with the switch, attaches pointer stars to declarators, adds one
blank line between top-level function definitions, and separates extended asm
operand sections without rewriting the template string. A fragment whose
conditional branches cannot be paired as a single concrete delimiter stream is returned unchanged with a diagnostic. In particular,
a result from `--check` does not mean every conditional configuration was styled.

## Shared frontend and source views

- Lex: AIRcc's existing lossless lexer with comments retained, plus a sidecar of
  original physical byte spans, trivia ranges and delimiter pairs. Coordinates
  refer to the unedited input, including CRLF and backslash-newline handling.
- Preprocessing: optional `--semantic` runs the real `fe_pp` with the supplied
  include paths and definitions. PP tokens have independent sequence IDs and
  source/expansion locations. A raw token ID is included only when the spelling,
  location and kind agree; generated or include-file tokens can have no raw ID.
- Parsing: a nullable observer in `FeOptions` records half-open PP token ranges
  for actual frontend declarations, statements, blocks, unbraced control
  bodies, record/enum/initializer braces, labels, top-level definition and
  declarator-pointer boundaries, and the `while` tail of `do`. These cost no
  extra token fields and are disabled by the compiler's ordinary invocation.
- Semantics: real typed declarations and expression nodes, including bit width,
  signedness and original source locations. Expression locations may be shared
  by synthesized conversions and are not unique lexical-token identities.
  Semantic formatting uses confirmed block boundaries and unary/binary operator
  roles. A proven direct call or control-header delimiter pair permits layout
  of the surrounding expression even if it contains nested macros. Unknown
  and macro-expanded argument interiors remain byte-preserved. Inactive branches
  remain conservative.

The renderer writes original token bytes and changes their intervening trivia.
Semantic mode also permits explicit brace pairs for a parser-confirmed nested
control body. The body range and immediately preceding header token must map
back to unexpanded raw source, with no comments between the header and body
and no protected directive/spliced lines in the range. C99+ already gives the
body its own scope; the pair makes that scope explicit without rebinding a
dangling else. Unusual labels at the body's brace depth and macros or conditional
source whose boundaries cannot be proven are not rewritten. Before accepting
a result, it re-lexes it and checks every significant and comment token's kind
and physical spelling, consuming only the
exact planned added brace pairs. Lexical mode inserts no tokens. It is
intentionally not an AST pretty printer: comments, macros and inactive
branches would otherwise vanish.
The standalone frontend, in-process native driver and formatter link a common
native frontend object library; only the embedded frontend entry point uses
`AIRC23_FE_EMBEDDED_MAIN`. Bazel reuses the same frontend source set. No C parser
is duplicated.

## Duplicate-code reports

`--duplicates` is a separate, read-only analysis mode. It does not invoke
the formatter, change the input, or suggest automatic refactoring. Pass one
or several C translation units (or `-` for stdin), with the same `-I` and
`-D` options as semantic mode. The report lists each group of duplicated
code with its significant-token count, occurrence count, and inclusive
physical path/line/column ranges. No duplicates produces empty stdout; both
a clean report and a report containing duplicates return status 0. Syntax
or preprocessing errors fail the command. Do not combine with
`--check`, `--write`, or either token-dump mode.

The detector uses the real C frontend's compound-statement and statement
ranges, and windows of two through eight consecutive AST siblings. It
finds exact source-syntax clones irrespective of indentation, line breaks
and comments, including repeated function bodies with different function
names. `--min-tokens N` controls the minimum significant-token count
(default 24). Hash matches are verified against actual token kinds and
spellings. Overlapping occurrences are not counted twice, and smaller
groups entirely contained in already reported ranges are omitted. Each
input is analyzed in its active preprocessing configuration. Ranges
containing macro-expanded/generated tokens, directives, inactive code or
included-file tokens are skipped rather than attributed to the wrong
physical location. Pass a header explicitly if it forms a standalone
translation unit and you want to examine its source.

The default matches exact source syntax. `--duplicates-renamed` additionally
normalizes consistent renaming of AST-proven automatic locals and parameters.
It compares their resolved broad type shape and relative binding occurrences
(including shadowing and repeated uses); it does not blindly replace all
identifiers. Global names, field names, unresolved identifiers, constants,
operators and type spellings remain significant. The typed frontend can fold
away some identifier references; those retain their exact spellings.
Noncontiguous fragments are not matched. Multi-file analysis uses the same
include/macro arguments for all supplied files.

Neither mode proves semantic equivalence: reported syntax may have different
meaning in different scopes, and broad type shape is not C type compatibility.
Review the findings before extracting shared code.

## Limits and testing

The default is conservative source-only formatting, requiring no project
headers; `--semantic` is opt-in because it requires a valid translation unit and
appropriate `-I` / `-D` arguments for project-specific dependencies. The hosted
Linux x86-64 build discovers the bundled headers (sibling build directory,
installed libexec directory, or `AIRC23_INCLUDE`) and native system include
paths. Those arguments describe one configuration, not every build variant.
Formatting changes line numbers (and thus `__LINE__` and debug locations);
it does not promise identical object files for arbitrary source. The semantic JSON view uses frontend IDs/locations, not a standardized
LSP token encoding. Complex declarators and macros still favor correctness
over blanket reflow; comments and inactive conditional subtrees stay conservative. Semantic
`--check` emits advisory diagnostics for unparenthesized assignments in if/while
conditions and obviously misleading unbraced-body indentation, without changing
programmer intent. Its exit status still describes formatting changes.
Source-only mode uses conservative brace layout and preserves possible macro invocation interiors; semantic mode is
recommended for polished source layout. For multiple files, use
`find ... -exec airfmt --check {} \;` or an explicit per-file loop. The
formatter's own C source is formatted using semantic mode; no repository-wide
reformatting is part of this patch.

`ctest -R '^airfmt_roundtrip$'` tests formatting/idempotence, C frontend parsing,
GCC runtime/stringification parity, token provenance, semantic expressions,
CRLF/splices, ambiguous conditionals, mode preservation, symlink refusal, nested
control bodies, the explicit nested-control rule, dangling else, do-while tail
placement, conditional/macro negative controls, compact initializers,
switch/case layouts, a packed 512-element array, macro header alignment and
stringification, pointer declarators, asm sections, assignment/indentation
advisories, hosted includes, exact and renamed clone reports, cross-file and
sibling runs, source coordinates, macro/conditional exclusions, and read-only
mode conflicts. Executable fixtures compare original
and formatted behavior for multiple branch configurations.
