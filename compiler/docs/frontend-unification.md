# Frontend unification: shared C/HolyC lexing

This is a historical Aiwnios integration note. Standalone AIR retains the
shared lexer/expression utilities and C23 frontend only, and does not ship
or test a HolyC source frontend. HolyC paths, paired runtimes, and results
below describe the separate [Aiwnios](https://github.com/aiwnios/Aiwnios)
product tree at the time of this work, not the standalone checkout.

## Producers in Aiwnios

| Producer | Lexer | Parser | IR handoff |
| --- | --- | --- | --- |
| AIRcc C23 | `compiler/c23/frontend/lex.c` (`Tokens`/`Tok`), preprocessing in `pp.c` | `compiler/c23/frontend/parser.c` | `emit_cir.c` lowers to `compiler/c23/frontend/cir.h` |
| HolyC C bootstrap | `compiler/holyc/frontend/lex.c` (`CLexer`/`CLexFile`, macro and inline-directive handling in `Lex()`) | `compiler/holyc/frontend/parser.c` | `compiler/holyc/frontend/cir.c` and `direct_handoff.c` over `c/cir.h` |
| Self-hosted HolyC | `Src/Lex.HC` | `Src/Prs*.HC` | `Src/AIWNIOS_CodeGen.HC` hands the CIR arena to C |

`c/hc_ir_mirror.h` is the crossing descriptor for the third row: C code that
walks HolyC-owned hash entries and CIR arrays needs packed mirrors of the
HolyC layouts. It exists because the two frontends do not share a compiled
representation, not because the HolyC layout is wrong. Removing it requires
the shared frontend to own those structures, not another translation table.

## What is shared now

`compiler/include/air/token.h` is the shared token record and stream
contract. `AirToken` covers the C preprocessing token (`Tok`) and the HolyC
token: kind, producer-owned text, source location, spacing/source flags,
pragma/ISA payloads and neutral slots for a producer token code and converted
literal value. `AirTokenStream` is a `peek`/`next`/`unget` vtable; a vector
adapter covers `Tokens`-shaped runs and the HolyC `CLexer` supplies a pull
adapter over `Lex()`. AIRcc's `Tok` is `AirToken`, and `CLexer` carries the
current `AirToken` plus its stream.

`compiler/include/air/lex.h` is the shared lexical core:

- one CP437/ASCII identifier-alphabet contract (`air_lex_ident_start`,
  `air_lex_ident_cont`) with per-dialect tables;
- one punctuation longest-match rule (`air_lex_punct_len`) with the C23
  digraph set and the HolyC operator set;
- one stateless token scanner (`air_lex_scan`) for spaces, newlines,
  comments (C non-nesting, HolyC nesting), identifiers, C pp-numbers,
  HolyC numbers, quoted literals and punctuation.

It owns no stream state, no file/include stack, no macros, no keyword hash,
no numeric conversion, no unescaping and no diagnostics. Those remain with
each producer, so the HolyC syntax, its dialects and the `CHashTable` memory
layout are untouched.

Adoption in this slice:

- **AIRcc C23**: `fe_lex_source` now classifies every token through
  `air_lex_scan`; only literal-header context (`contextual_header`) and the
  non-ASCII invalid-identifier recovery stay local. UCN/UTF-8 validation is
  supplied back to the scanner as the `ext_id` hook, so XID and NFC checks
  remain in the C frontend.
- **HolyC C bootstrap**: the CP437 alphabet and continuation scan come from
  the shared core, and multi-byte punctuation is consumed by the shared
  longest-match rule before the existing `Lex()` switch. Macro expansion,
  `#if`/`#include`/`#define` handling, numeric conversion, string unescaping
  and hash lookup remain in `Lex()`.

The self-hosted `Src/Lex.HC` is unchanged.

## Expression parser

`compiler/include/air/expr.h` is the shared precedence-climbing core.  The
dialect descriptor now records precedence polarity: C keeps "larger number
binds tighter" and HolyC's historical table is inverted (comma is the largest
number, unary operators the smallest).  Precedence is signed because HolyC's
grouping and index markers sit at -1.

The HolyC C bootstrap `ParseExpr` is now a client of that core instead of its
own shunting yard.  Its old switch actions became hooks:

- `primary`: literals, names, strings, characters, `sizeof`, `offset` and
  parenthesized expressions; a token that starts another operand continues
  the primary, preserving HolyC's juxtaposition idiom.
- `prefix`: unary `+ - * & ~ !` and pre `++`/`--`.
- `infix`: binary operators, assignments, comma and the operand-position
  spelling of `~`/`!`.
- `postfix`: call/cast `( )`, index `[ ]`, member `.`/`->` and post `++`/`--`.

Both parsers handle the conditional operators `a ? b : c` and `a ?: b`.
The arms are parsed between `IC_GOTO_IF`/`IC_LABEL`, so only the taken arm is
emitted and executed; the value crosses the merge in a hidden local and
`a ?: b` stores `a` before branching so it is evaluated once.  The AIR backend
preserves the operand stack across those merges for labels marked
`CMF_TERNARY_MERGE` (ordinary `if` labels keep the old reset) and drops the
already-evaluated Elvis arm from the restored snapshot.  The self-hosted
`Src/AIWNIOS_PrsExp.HC` keeps its dialect quirks and shunting yard; it reduces
the condition at `PREC_TERNARY`, parses each arm with its own `CPrsStk`, and
stops the last arm at assignment/comma with `PEF_TERNARY_ARM`.

`AIWN_DUMP_PARSE_IR` records the raw CIR before optimization.
`tests/frontend/check_expr_ast.py` compares Fixture* dumps against golden
`.ast` files, and `tests/frontend/check_conditional_expr.py` checks the
runtime behavior of the conditional operators in the C seed and in the
self-hosted compiler.

## Still two paths

- Stream shape: `Tokens` is a materialized vector with random access; HolyC is
  a pull stream over `CLexer` with a file/include stack and one-token
  lookahead, so its stream has no `unget`.
- Parser and declaration grammar: the C and HolyC parsers remain separate,
  and the C parser still indexes its token vector directly.  Expression
  parsing is shared in the C seed; the self-hosted `Src/AIWNIOS_PrsExp.HC`
  still has its own shunting yard.
- Type construction, name lookup and diagnostics.
- CIR ownership: C23 CIR is AIRcc-owned; HolyC CIR crosses from the
  self-hosted runtime through `hc_ir_mirror.h`.

## Next slices

1. Move the HolyC `CLexer` stream onto the shared token record while keeping
   `Lex()`'s directive and macro behavior.
2. Align the self-hosted `Src/AIWNIOS_PrsExp.HC` with the shared expression
   core (it still implements its own shunting yard over `PREC_*`), and move a
   declaration path onto a shared parser core with dialect hooks for HolyC's
   inline directives, `asm` blocks and types.
3. Retire `hc_ir_mirror.h` once the shared frontend owns the HolyC symbol
   and CIR structures.
4. Owner-requested interop follow-ups, after the parser foundation:
   struct-by-value argument passing/return in HolyC matching the existing AIR
   ABI where possible. `decltype` in expression position is implemented in
   both frontends: `decltype(object)`, `decltype(zero_arg_call())` and
   `decltype((expression))` return the operand's type without emitting it,
   and the type is consumed by a cast, `sizeof` or a declaration.
   `tests/frontend/check_decltype_expr.py` covers both frontends and
   `tests/frontend/expr/decltype.HC` is the C seed golden AST.

## Differential frontend test

`tests/frontend/check_frontend_diff.py` compiles one shared corpus
(`tests/frontend/diff_corpus.HC`) with both frontends.  It compares the
runtime value of every expression and the raw CIR dump of every function
after normalization (locals, calls, conversion spellings and merge labels
are frontend-private; prologue bookkeeping is removed).  Documented
exceptions are listed in the script: seed-side cast defects where the
self-hosted result is the C-correct one, and pointer-scaling nodes that
only the self-hosted parser emits because the C seed leaves element
scaling to the backend.  The corpus covers casts, compound-assignment
promotions, call/return conversions and integer width truncation. The native
x86-64 paired-toolchain CTest requires a CIR dump for every fixture and checks
the raw F64 bits of `2.9` and `1e-310`. For an exactly representable decimal
mantissa and power of ten, the self-hosted lexer divides once; it retains the
existing scaling outside that domain so a representable subnormal is not
lost to an overflowing reciprocal denominator.

## Verification for this slice

- `air_lex` unit test (`compiler/tests/test_air_lex.c`) covers both dialects'
  identifier alphabets, dollar policy, punctuation tables, comments, literal
  prefixes and number forms.
- The full AIRcc test suite (305 tests) passes.
- Token parity: `AIWN_LEX_STREAM_DUMP` records every shared HolyC token next
  to the legacy `CLexer` fields. `tests/backend/check_lex_token_parity.py`
  validated 452,949 tokens from a full HCRT bootstrap with zero mismatches.
- HCRT parity: a bootstrap with the change reproduces the baseline image
  except for one host pointer field (8 bytes near the end of `HCRT2.BIN`) that
  already varies between two runs of the unmodified merged tree under ASLR;
  `HCRT2.DBG.Z` is byte-identical. The 25 paired HolyC/AIRcc tests pass.
