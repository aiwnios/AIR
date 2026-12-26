# APLcart in the AIRPL editor

Type `mean` at the interactive prompt to see an APLcart hint. Press **Ctrl-G**
to open the offline idiom list. A matching word or glyph sequence immediately
before the cursor becomes the initial search. On an empty line the list starts
unfiltered. The existing **Tab** symbol completion and **Space** auto-conversion
are unchanged.

- Type keywords, a sequence of APL glyphs, or several space-separated terms.
  All terms must match the label, aliases or upstream syntax; ASCII ignores case.
- **↑/↓** (or **Ctrl-P/N**) select; **Home/End** jump to the first/last result.
  **Backspace** removes a Unicode codepoint; **Ctrl-U** restores the whole list.
- **Enter** inserts the previewed, parenthesised example, replacing only the
  initial search token if there was one. It does **not** run the line: change
  the literal inputs as desired, then press Enter again to evaluate.
- **Tab inside the list** inserts the upstream template instead, preserving
  its named arguments (such as `N` or `Ym`). Bind them or edit them in place.
- **Esc**, **Ctrl-G** or **Ctrl-C** closes the list without changing the draft
  or cursor. Pasted newlines remain search text and cannot accept a result.

For instance, on a fresh line type `mean`, **Ctrl-G**, **Enter**. The resulting
expression is `((+⌿÷≢)2 4 9)`; evaluating it gives `5`. For a two-argument
example, open the list from an empty prompt and search for `dot product`.
The preview uses actual numeric arguments instead of unbound placeholders.
Like the editor, the palette counts codepoints rather than grapheme clusters
and assumes one terminal cell per APL glyph. Terminal palettes are not
activated in pipe/script mode.

## Source and coverage

This is a hand-picked, offline **30-entry subset**, not the whole APLcart search
engine. Each record in [repl_aplcart.def](repl_aplcart.def) identifies its exact
source line and syntax in [Adám Brudzewsky and contributors' table.tsv at
ecb15db](https://github.com/abrudz/aplcart/blob/ecb15db9011e7afe2da73c4092646d9b2b215c1a/table.tsv).
The short labels, extra keywords and literal examples are maintained here.
All 30 inserted expressions are evaluated against fixed expected results in the
AIRPL reference and forced-JIT modes with the default index origin (`⎕IO←1`).
This tests those examples, not every possible argument or Dyalog feature.

Upstream's [license at that revision](https://github.com/abrudz/aplcart/blob/ecb15db9011e7afe2da73c4092646d9b2b215c1a/LICENSE)
is MIT with an explicit notice exception for table.tsv and the public-facing
site. We still preserve the [copyright and license](third_party/aplcart/LICENSE).
Upstream table SHA-256:
`805fc2cbe69813969b69e0fea51be26eca8a5a93ff96fc8aa7a7ec37577ff983`.
No external services, runtime downloads, fonts, or Dyalog installation are needed.
