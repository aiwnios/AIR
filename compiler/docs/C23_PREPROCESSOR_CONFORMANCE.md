# Original AIR preprocessor: C23 phase 1–4 coverage

Normative clause numbers below refer to WG14's publicly readable
[N3220 post-Strasbourg draft](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3220.pdf),
using its C23 wording and excluding later C2y proposals. The earlier public
[WG14 N3096 C23 committee draft](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3096.pdf)
and [WG14 C23 issue log](https://www.open-std.org/JTC1/SC22/WG14/issues/c23/log.html)
are useful cross-references; issue-log proposals are not treated as adopted C23
requirements.

The probe links `common.c`, `lex.c` and `pp.c` only. It never uses an external
preprocessor on candidate input and never links semantic parsing or code
generation. The optional oracles process the same test files independently.
This is a requirement matrix with named examples, **not** a claim of overall
C23, GCC or Clang conformance.

## Requirement matrix

| C23 clause | Original implementation and tested observable | Remaining or deliberately separate |
|---|---|---|
| 5.1.1.2 phases 1–3; 6.4 | UTF-8 input; initial BOM and CRLF mapping, physical line accounting after splices; comments as separating whitespace; longest preprocessing tokens; no C23 trigraph substitution. `phase1-*`, `phase3-*`, `macro-splice-comment-digraph` | Physical columns after splices and complete legacy-dialect phase handling are not certified. Full-source UTF-8 validation across comments and skipped groups is not tested. Missing final newline is accepted as an extension. |
| 6.4.2.1, 6.4.3, 6.4.6 | XID and NFC checks; UCN and UTF-8 identifier lookup use the same semantic spelling, retaining raw spelling for stringify/paste/redefinition. Digraphs act as the same punctuator but stringify as written. `ucn-name-original-spelling`, `phase1-nfc-reject`, `macro-ucn-parameter-different-spelling` | Only C23 four/eight-hex UCNs are expected; named/delimited GNU/Clang extensions and identifier diagnostics after handoff are separate. Dollar signs are presently accepted as an identifier extension. |
| 6.10.1, 6.10.2 | Directive boundaries; nested conditional choices; skipped conditions not evaluated; `true`, `false`, `defined`, `elifdef`/`elifndef`; required diagnostics for malformed operands and extra tokens on active `#else`/`#endif`. `elifdef-*`, `else-extra`, `endif-extra` | GNU mode preserves support for conditionals inside macro arguments. C23 does not prescribe that behavior, and some C23 directive-placement cases are currently under WG14 discussion. |
| 6.4.4.2, 6.4.4.5, 6.6, 6.10.2 | Strict integer prefixes, suffixes and separators; LP64 intmax/uintmax conversion; signed overflow diagnostics, short circuit and unevaluated comma operands; narrow/wide and UCN character constants, checked escape ranges. `int-*`, `intmax-*`, `char-*` | Implementation-defined choices: signed char by default; arithmetic right shift; plain multichar constants retain final four UTF-8 bytes. Diagnostics for some undefined arithmetic are stricter than GNU mode. Complete unevaluated-expression grammar and any >64-bit preprocessing integer model remain outside coverage. |
| 6.4.7; 6.10.2, 6.10.3 | Opaque direct header name, including spaces/parentheses; computed header name expanded once; bad queries diagnose; physical lookup retained after `#line`. `conditional-header-*`; `preprocess.py` search, guards and GNU include_next cases. | Quoted paths search source-relative then configured include/system paths; angle names search configured paths. Computed angle-name whitespace mapping and nested computed query delimiters are not exhaustive. |
| 6.10.1–2, 6.10.4.1–5 | Resource-byte results are comma-separated; limits clamp to size; missing resources distinct from empty, including zero limits; prefix/suffix omitted on empty; if_empty replaces whole directive; strict bracket/brace/paren balancing, computed delimiters and availability operators in resource limits, and prohibition of `defined` in embed limits. `embed-*` | Separate `--embed-dir` lookup. GNU offset/base64 and compatibility for unknown unprefixed query parameters are tested only by extension fixtures. Resources are regular files on this target. Memory/address-space bounds still apply to token output; no streaming output contract. |
| 6.10.2, 6.7.13 | Attribute query validates the attribute-token shape, unknown vendor attributes give zero. The implemented `deprecated`, `maybe_unused` and `nodiscard` report 202311; parsed-but-ignored standard attributes still report 0. GNU packed/aligned/mode remain individually allowlisted. `attr-*` | See [declaration attribute diagnostics](C23_ATTRIBUTES.md) for what the three supported attributes do. Other standard attribute semantics remain separate. |
| 6.10.5–6.10.5.5 | Object/function replacements, original spelling for redefinition, argument prescan, hide-set rescans, whitespace-sensitive stringify, placemarker paste and variadic tokens/VA_OPT. `macro-*`, `nested-rescan-*`, `vaopt-*`; both upstream VA_OPT selections. | Some malformed paste is undefined rather than a required diagnostic. Full hide-set boundary coverage and whitespace-preserving `-E` formatting are not claimed. Macro recursion is limited; only selected translation-limit witnesses run. |
| 6.10.6–6.10.7 | Macro-replaced decimal `#line` with C23 digit separators; filename decoding and safe `__FILE__` re-emission; range, ordinary string, and trailing-token constraints; `#warning` reports unexpanded spelling. `line-*`, `warning-*` | GNU numeric line markers are separately accepted. An escaped NUL in a presumed filename is rejected; this implementation uses NUL-terminated paths. |
| 6.10.8–6.10.11 | Null directives, _Pragma processing for supported controls, core mandatory macro values including UTF-16/32, predefined standard-name protection in strict mode. `c23-predefined-macros`, `macro-reserved-*`; `preprocess.py` pragma test. | Standard floating/contraction and environment pragmas are not implemented semantically. Unknown pragmas are ignored and may be lost from output. Compiler extensions and environment feature macros require independent verification. |
| 5.2.5.2 | Implemented include-depth cap is 200, over the 15-source nesting minimum. Macro/condition structures use allocated storage rather than tiny static limits. | No full simultaneous translation-limits witness or stress claim. |

## Building and interpreting the gates

```sh
python3 tests/c23/frontend/pp_conformance.py --gcc /usr/bin/gcc --clang /usr/bin/clang
python3 tests/c23/frontend/preprocess.py
python3 tests/c23/frontend/upstream_pp.py \
  --tinycc /path/to/tinycc --gcc-src /path/to/gcc \
  --clang-src tests/c23/clang/upstream
ctest --test-dir build -R air_c23_pp_conformance --output-on-failure
```

The CTest gate uses a prebuilt isolated native probe and needs no external C
preprocessor. The standalone script can build that probe from source. See
[C23 preprocessing validation](C23_PREPROCESSOR_VALIDATION.md) for the upstream
selections and pinned source versions. A comparable positive result means the
same preprocessed token stream, not textual `-E` whitespace or line markers.
A comparable negative means a diagnostic and nonzero exit; full warning counts,
message text, and locations are not claimed. Native negative cases also check
a relevant diagnostic fragment.

* 52/52 original focused fixtures passed, 80 selected comparisons matched
  GCC 16.2.1 (20261122) and Clang 23.1.5, and 25/25 existing local PP fixtures passed.
* Unchanged upstream inputs: TinyCC 21/21 C cases, GCC 33/33 selected GNU23
  cases, Clang proposal PP 2/2. These are selected tests, not whole suites.
* Baseline GCC warns and exits zero for a prefixed multichar literal in
  preprocessing even under `-pedantic-errors`; Clang and AIR reject it.
* Clang 23.1.5 gives a non-FOUND result for `__has_embed("data.bin" limit(9))`
  with a three-byte resource, although its actual `#embed` emits all three
  bytes. AIR and GCC classify the resource as FOUND and clamp to three bytes
  as described by 6.10.2 and 6.10.4.2. This query is a GCC-only comparison and
  the paired directive has both oracles.
* GCC and Clang differ on the requirement that a macro redefinition's
  parameter spelling be identical when one uses UCN and one direct UTF-8.
  The native fixture checks the diagnostic regardless of that divergence.
* GNU ELF interoperability: the empty x86-64 `__USER_LABEL_PREFIX__` now
  stringifies the glibc C23 redirect to `"__isoc23_strtoul"`, not a fabricated
  `"__USER_LABEL_PREFIX____isoc23_strtoul"` symbol.
* Hosted Linux `stdio.h` must not inherit glibc's legacy assumption that unknown
  compilers support Annex F and Annex G. The original bundled capability hook
  preserves standard identifiers and opts out of unsupported declarations.
* A standalone PP probe linked from the three AIR-generated phase-1–4 objects
  replayed all 50 then-existing focused cases and all 56 selected upstream
  comparisons on frozen 8ccae7f. The probe harness was also AIR-compiled with
  only GNU as for assembly; the final link consumed objects only.
* As a separate bootstrap check, 23/23 translation units for the original
  frontend, default libair, and airc passed native preprocessing with the
  project's bundled headers, include directory and Linux system headers, with
  no forged GNU compiler identity. This is not a self-hosting or kernel result.
