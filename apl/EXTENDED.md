# AIRPL: Dyalog and Dyalog APL Extended primitives

The reference for standard APL here is the **Dyalog 20.0 Unicode edition**.
The historical [Dyalog APL Extended](https://github.com/abrudz/dyalog-apl-extended/tree/26c86ab0c89c816450262681cd4d16931c8a4c6d)
project is a separate APL library by Adám Brudzewsky, released under the
[MIT license](https://github.com/abrudz/dyalog-apl-extended/blob/26c86ab0c89c816450262681cd4d16931c8a4c6d/LICENSE)
(© 2018 Adám Brudzewsky). The source revision and license were checked when
implementing these primitives. These are native AIRPL implementations with
original tests: no Extended workspace, network fetch, or Dyalog runtime is
loaded by AIRPL.

## Selection and scope

| Form | Meaning and verification |
|---|---|
| `⍸Y` | [Where](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/where/). A nonnegative count at each position repeats that coordinate. Vector input returns ordinary indices; other ranks return enclosed coordinate vectors in row-major order. Honors `⎕IO`. AIRPL's existing integral-index conversion and memory limits apply. The multiplicity extension in the historical library is now standard Dyalog. Dyadic Interval Index and inverse Where are not implemented. |
| `≠Y`, `∪Y` | Dyalog [Unique Mask](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/unique-mask/) and [Unique](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/unique/) compare **major cells**, not flattened elements. The mask identifies first occurrences; Unique preserves their order, retaining the trailing shape. Exact integer/character cells use a hash index with full collision comparison; tolerant cases must compare earlier cells rather than treating tolerance as a hash equivalence. Dyadic `≠` remains elementwise inequality. |
| `X∪Y`, `X∩Y`, `X~Y` | Dyalog [Union](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/union/), [Intersection](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/intersection/), and [Without](https://docs.dyalog.com/20.0/language-reference-guide/primitive-functions/without/). These preserve order **and duplicates**; Union appends the right items absent in the original left argument. The left input is scalar/vector. Without searches all right items, even in a matrix; Union and Intersection take scalar/vector right arguments. The historical library's higher-rank set extensions are not enabled. |
| `f⍥g`, `f⍛g` | [Over](https://docs.dyalog.com/20.0/language-reference-guide/primitive-operators/over/) applies `g` to the arguments before `f`. [Behind](https://docs.dyalog.com/20.0/language-reference-guide/primitive-operators/behind/) computes `(f X) g Y`, using `Y` in place of `X` when called monadically. Implemented for function operands; array-depth operands in historical Extended are not supported. |
| `⍧Y`, `X⍧Y` | Non-conflicting [Extended Nub Sieve and Count In](https://github.com/abrudz/dyalog-apl-extended/blob/26c86ab0c89c816450262681cd4d16931c8a4c6d/LeftShoeStile.dyalog). The monad agrees with modern Dyalog Unique Mask. The dyad returns, for each major cell of the left argument, the number of matching major cells in the right. Implemented for equal positive ranks and for scalars/vectors; other mixed-rank cases are explicitly rejected. |

The historical library and current Dyalog are **not interchangeable**. In
particular Extended gives monadic `≠` a different meaning; AIRPL uses current
Dyalog semantics and does not shadow it when the library's `⍧` is available.
The library also describes inverse forms, rank-extended operators (including
Depth and Under), inferred-axis reshape, string formatting and namespace facilities,
character case and probability domains, plus other new glyphs. These are not
implied by supporting a few shared primitives. See each upstream function body
for its rank/domain rules, not just the README title. Native Dyalog comparison,
empty nested prototypes, `⎕DCT`, broader numeric types, and an exhaustive
feature matrix remain separate work. The `major_cells.apltest` fixtures and
`major_cells_oracle.py` check values and rank across AIRPL modes without a
Dyalog installation.
