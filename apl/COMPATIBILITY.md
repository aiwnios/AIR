# AIRPL and Dyalog APL

AIRPL implements a subset of Dyalog APL with an additional ASCII dialect. Its
reference evaluator is an AIRPL implementation, not a Dyalog interpreter.
Agreement between it and the JIT is necessary, but it does not establish
Dyalog compatibility. The examples below use Dyalog 20.0's language reference
as the specification and run locally without a Dyalog installation.

| Area | Supported or tested here | Remaining differences |
| --- | --- | --- |
| [Take](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/take/) and [Drop](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/drop/) | Counts apply to leading axes; omitted axes keep their full extent. An empty count vector leaves the argument unchanged. Scalar right arguments extend to the requested rank. Overtaking simple data uses its fill element; overtaking a nonempty boxed array uses a prototype derived from its first item. | Empty boxed arrays do not retain an independent nested prototype. AIRPL has an eight-axis rank limit. Extended-precision fractional counts and bracket axis qualification are outside this slice. |
| [Dyadic transpose](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/dyadic-transpose/) | Permutations and repeated axes (diagonals) honor index origin; repeated dimensions use their minimum extent. Nonempty results share the source buffer, including strided and packed-bit input. Missing, fractional and out-of-range axis labels are rejected. | Subject to AIRPL's rank and numeric representation limits. |
| [Not match](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/not-match/) | Dyadic `≢` is the complement of AIRPL's structural match, not element-by-element inequality. Monadic `≢` remains tally. | It inherits existing match limitations, including empty nested prototypes. |
| [Reduce evaluation order](https://docs.dyalog.com/20.0/language-reference-guide/primitive-operators/reduce/#evaluation-order) | Dyalog specifies left-to-right addition and multiplication for simple vectors. Normal evaluation uses this order for unqualified simple numeric vector `+/`, `×/`, `+⌿` and `×⌿`. A three-number cancellation or underflow example can distinguish the modes. | The explicit `--unordered-fold` policy permits regrouping, while `--strict-fp` preserves AIRPL's older right-fold contract. Order-sensitive F64 reductions can cost throughput. This guarantee does not cover nested arguments, rank qualifications, or all floating-point operations; AIRPL's extended numerics and overflow promotions differ from Dyalog. |
| [Glyphs and primitive functions](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/) | UTF-8 glyphs coexist with ASCII names. | `2*3` means multiplication in AIRPL, not Dyalog power. Where (`⍸`), Find (`⍷`), Union (`∪`), dyadic Without (`~`), Encode/Decode (`⊤`/`⊥`) and dyadic Pick (`⊃`) are not implemented. Monadic `↑` still means first rather than Mix, and monadic Split is absent. |
| [Bracket indexing](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/indexing/) | Scalar or array indices into a vector. | Matrix axis lists such as `M[2;1]`, omitted axes, nested reach indexing and indexed assignment need separate parser/evaluator work. Semicolon is also an existing ASCII statement separator. |
| Workspace and system facilities | Trains, dfns, bindings and a subset of system facilities including `⎕IO` and `⎕CT`. | Namespaces, classes, tradfns and many system functions (including `⎕UCS`) do not have Dyalog parity. Most Dyalog system/session commands are absent. |
| Terminal editor | CSI/SS3 arrows, Home/End/Delete variants, Ctrl-left/right and Alt-b/f word movement, Ctrl-W, Ctrl-B/F, Ctrl-P/N, restoration of the draft after history browsing, and literal bracketed paste. Ctrl-C cancels the draft; Ctrl-D on an empty draft exits. | The editor is not RIDE. Its horizontal viewport counts codepoints, not grapheme clusters or East Asian display width. POSIX behavior is covered by real PTY tests. Win32 input maps onto the same portable decoder; Windows runtime testing is separate. |

**Pasting.** In a terminal with bracketed paste, newline and tab become spaces
and never submit the line. An oversized paste is rejected as a unit. Ordinary
typed keywords inside quoted strings and comments are not auto-converted.
Redirected input uses the existing non-interactive reader without terminal
escape sequences.

**Next conformance work.** Start by testing parser/evaluator indexing and
assignment (including order of effects), then add nested empty prototypes and
Mix/Split, followed by primitive/operator and system-function coverage. Keep the
ASCII and Dyalog glyph interpretations explicit. An opt-in Dyalog-runtime
comparison harness should compare shape, element type/prototype, values and
error classes, not formatted output alone. A full-conformance claim would need
a versioned language and system-facility coverage matrix and independent oracle.
