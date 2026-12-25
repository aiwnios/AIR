# AIRPL — Dyalog-Referenced APL on AIR

`apl/` is a Dyalog-referenced APL prototype built directly on top of **AIR** (`libair.a`), parallel to `c23/`.
It pairs **Dyalog APL semantics, trains, dfns, tolerant comparison (`⎕CT ← 1e¯14`), nested/boxed arrays, strings, complex numbers, and zero-dependency automatic bignums** with **clean ASCII spellings** (zero J digraphs), an **interactive UTF-8 terminal REPL**, a **readable Whitney-inspired C macro DSL (`apl/apl_dsl.h`)**, a **compiled 26-idiom recognizer**, and **direct fused lowering to native `AIR_V128` SIMD machine code** without introducing a second SSA IR.

---

## Quick Start

From the AIR build directory (e.g. `build/`):

```bash
cmake --build build --target airpl test_air_apl -j
./build/airpl                              # interactive UTF-8 REPL
./build/airpl -e '+/ iota 100'             # one-shot expression
./build/airpl --fast --stats script.apl    # associative FP/SIMD reductions + JIT stats
./build/test_air_apl                       # differential JIT-vs-ref suite + benchmarks
```

### CLI Flags & REPL Meta-Commands

| Flag / Command | Effect |
|---|---|
| *(default)* / `]strict` | **Dyalog-fast**: V128 SIMD for maps, `+/`, `×/`, `⌊/`, `⌈/`, `+.×`, guarded `÷`, and rank-cell loops; checked `I64 → F64` overflow promotion & finite `F64` (`-/` always exact right-fold) |
| `--strict-fp` / `]strict-fp` | Opt-in scalar right-to-left FP reduction order (`0.0` ULP right-fold) |
| `--fast` / `]fast` | Opt-in wrapping `I64` and unchecked FP finiteness |
| `--no-idioms` / `]idioms` | Toggle compiled APLcart/Dyalog idiom recognition (default `on`) |
| `--ref` / `]ref` | Disable AIR JIT (run scalar reference evaluator only) |
| `]jit` | Re-enable AIR JIT |
| `--io=0` / `--io=1` / `]io 0` / `]io 1` | Set index origin `⎕IO` (default `0`) |
| `--ct=<val>` / `]ct <val>` | Set comparison tolerance `⎕CT` (default `1e¯14`, matching Dyalog; `0` = exact IEEE) |
| `--no-bignum` / `]bignum` | Toggle automatic `I64 → BIG` and `F64 → BIGF` arbitrary-precision promotion (default `on`) |
| `--prec=<bits>` / `]prec <bits>` | Set arbitrary-precision `APL_BIGF` mantissa precision in bits (default `256` ≈ 77 digits) |
| `--no-tiered` / `]tiered` | Toggle AIR's multi-tier JIT (`T0` baseline → `T1` SSA/sched → `T2` PGO/e-graph, default `on`) |
| `]type <expr>` | Print upfront inferred type, `[lo..hi]` range, bit-width, overflow flags, and working-set byte estimate |
| `]autoconv` | Toggle automatic ASCII keyword → APL glyph conversion on Space in the REPL (default `on`) |
| `--stats` / `]stats` | Print JIT compile count, cache hits, SIMD runs, rank-cell runs, idiom hits, and compile time |
| `Ctrl+?` / `F1` / `Alt+?` / `]help` | Pop up the boxed quick-reference card in the REPL |

### Interactive REPL Experience

When running in a TTY, `airpl` provides a raw-mode UTF-8 line editor:

- **Live ASCII → APL glyph conversion**: typing exact ASCII keywords followed by `Space` automatically converts them in place (`iota ` → `⍳ `, `rho ` → `⍴ `, `grade ` → `⍋ `, `rank ` → `⍤ `, `<- ` → `← `, `<= ` → `≤ `, `o. ` → `∘. `, etc.). Toggle anytime with `]autoconv`.
- **Fuzzy + prefix symbol suggestions**: as you type any ASCII word or fragment (e.g. `gra`, `sort`, `sh`, `tly`), a live ranked bar immediately below the prompt shows matching APL glyphs and their monadic/dyadic roles. Press **`Tab`** to replace the current token with the top match.
- **Bottom-right status hint**: the status bar keeps a subtle right-aligned `Ctrl+? help · Tab→glyph` hint; pressing **`Ctrl+?`** (or `F1` / `Alt+?`) opens the full refcard popup and restores your in-progress line on any key.
- **Non-TTY fallback**: redirected pipes and scripts bypass raw terminal mode cleanly.

---

## Syntax Reference

Every primitive and operator works interchangeably in **standard UTF-8 APL** or **clean ASCII** (never J digraphs). Evaluation is strictly **right-to-left** with equal precedence for all functions, matching Dyalog APL.

### Scalar Arithmetic, Comparison & Logic

| UTF-8 | ASCII | Monadic (`f Y`) | Dyadic (`X f Y`) |
|---|---|---|---|
| `+` | `+` | identity (complex conjugate for `C128`) | add |
| `-` | `-` | negate | subtract |
| `×` | `*` | signum (`¯1`, `0`, `1`) | multiply |
| `÷` | `%` | reciprocal (`1 ÷ Y`) | divide (`0 ÷ 0 = 1`, Smith's formula for complex) |
| `⋆` | `**` | exponential (`e^Y`) | power (`X^Y`; negative real fractional power → `C128`, e.g. `¯1 ⋆ 0.5 → 0J1`) |
| `⍟` | `ln` | natural log (`ln Y`; negative real → `0Jπ`) | base-`X` log (`log_X Y`) |
| `⌊` | `min` | tolerant floor (`⎕CT`) | minimum |
| `⌈` | `max` | tolerant ceiling (`⎕CT`) | maximum |
| `\|` | `abs` | magnitude / absolute value (`C128 → F64`) | Euclidean residue (`0 \| Y = Y`) |
| `<` `≤` `=` `≥` `>` `≠` | `<` `<=` `=` `>=` `>` `!=` | — | `⎕CT`-tolerant boolean (`0`/`1`) comparison |
| `∧` `∨` | `and` `or` | — | boolean AND / OR |
| `~` | `not` | boolean NOT | — |
| `¯` | `¯` | negative numeric literal (`¯3.5`, `1e¯4`) | — |

### Structural, Selection, Grade & Index-Of

| UTF-8 | ASCII | Monadic (`f Y`) | Dyadic (`X f Y`) |
|---|---|---|---|
| `⍴` | `rho` | shape vector (`I64`) | reshape (zero-copy if contiguous & equal count; cyclic fill otherwise) |
| `⍳` | `iota` | index generator (`⎕IO .. ⎕IO+Y-1`) | **Index-Of** (`X ⍳ Y`: first index of each `Y` in rank-1 `X`, or `≢X+⎕IO` if absent) |
| `,` | `,` | ravel to 1D (zero-copy if contiguous) | catenate along last axis |
| `⍉` | `tr` | reverse axes (zero-copy view) | — |
| `⌽` | `rev` | reverse last axis (zero-copy view) | rotate last axis |
| `⊖` | `rev1` | reverse first axis (zero-copy view) | rotate first axis |
| `≢` | `tally` | leading-axis extent (`1` for scalar) | — |
| `⍋` | `grade` / `gradeup` | stable ascending grade permutation | — |
| `⍒` | `gradedown` | stable descending grade permutation | — |
| `↑` | `take` | first element | take (zero-pads if `|X| > extent`) |
| `↓` | `drop` | — | drop |
| `⊃` | `first` | first / disclose (unbox rank-0 `BOX`) | — |
| `⊂` | `box` / `enclose` | enclose (no-op on simple scalars, matching Dyalog) | — |
| `≡` | `match` / `depth` | array nesting depth (`0` scalar, `1` simple, `2+` nested) | deep structural match (`0`/`1`) |
| `⍬` | `zilde` | empty numeric vector (`0 ⍴ 0`) | — |
| `'text'` | `'text'` | character scalar (`'a'`) or UTF-32 vector (`'hello'`, `''` escape, `' '` prototype) | — |
| `3J4` | `3J4` | complex scalar/vector literal (`¯1.5J¯2.5`, `0J1`) | — |
| `⊢` / `⊣` | `right` / `left` | identity | return right / left argument |
| `Y[I]` | `Y[I]` | — | 1D/major-cell indexing (`⎕IO`-adjusted) |
| `←` | `<-` | — | bind array, train, or dfn |
| `⋄` | `;` | — | sequential statement separator |
| `⍝` | `//` | — | line comment |

### Operators

| UTF-8 | ASCII | Meaning |
|---|---|---|
| `f/` / `f⌿` | `f/` | reduce along last / first axis (strict right-fold by default) |
| `M / Y` / `M ⌿ Y` | `M / Y` | replicate / compress when left operand is an array |
| `f\` / `f⍀` | `f\` | prefix scan along last / first axis |
| `f⍨` | `f self` | monadic selfie `Y f Y`; dyadic commute `Y f X` |
| `f¨` | `f each` | apply `f` across elements |
| `f.g` | `f.g` | inner product (e.g. `A +.× B` / `A +.* B` dense 2D matmul) |
| `∘.g` | `o.g` | outer product (`(1 2 3) ∘.× (10 20 30)`) |
| `f⍤r` | `f rank r` | Dyalog rank operator (e.g. `10 20 30 (+⍤0 1) M`, `+/⍤1 M`) |
| `f∘g` / `A∘f` / `f∘B` | `beside` | Dyalog beside composition and curried left/right binding |

### Dyalog Trains

A parenthesized (or assigned) sequence ending in a function forms a first-class Dyalog train, grouped strictly right-to-left:

- **2-train atop** `(f g)`:
  - Monadic: `(f g) Y  ≡  f (g Y)`
  - Dyadic: `X (f g) Y  ≡  f (X g Y)`
- **3-train fork** `(f g h)`:
  - Monadic: `(f g h) Y  ≡  (f Y) g (h Y)`
  - Dyadic: `X (f g h) Y  ≡  (X f Y) g (X h Y)`
- **A-train** `(A g h)` (constant array left tine):
  - Monadic: `(A g h) Y  ≡  A g (h Y)`
  - Dyadic: `X (A g h) Y  ≡  A g (X h Y)`
- **N-trains (`N ≥ 4`)**: grouped right-to-left into 3-trains with an optional leading 2-train.

```apl
mean  ← (+/ ÷ ≢)           ⍝ 3-train fork: sum divided by tally
dot   ← (+/ ×)             ⍝ 2-train atop: fused dot product
dist2 ← (+/ (×⍨ -))        ⍝ squared Euclidean distance (CSEs `X - Y` once!)
poly  ← ((1 + ⊢) × (¯1 + ⊢))
```

### Dfns (`{ ... }`)

Dfns are first-class lexical functions supporting guards, local bindings, default left arguments, and recursion:

| UTF-8 | ASCII (inside `{...}`) | Meaning |
|---|---|---|
| `⍵` | `w` / `omega` | right argument |
| `⍺` | `a` / `alpha` | left argument |
| `∇` | `rec` / `del` | self-recursion reference |
| `cond : expr` | `cond : expr` | guard — if `cond` is scalar `1`, return `expr` immediately |
| `⍺ ← default` | `a <- default` | bind default `⍺` when called monadically |
| `t ← expr` | `t <- expr` | strictly local variable (never modifies outer workspace) |

```apl
fact ← {⍵ ≤ 1 : 1 ⋄ ⍵ × ∇ ⍵ - 1}
norm ← {(+/ ⍵ × ⍵) ⋆ 0.5}
axpy ← {⍺ ← 2.0 ⋄ ⍺ × ⍵ + 1.0}
```

Single-expression dfn bodies (like `{+/ ⍵ × ⍵}` or `{⍺ + 2 × ⍵}`) route directly through `apl_try_eval_jit()`, receiving the same fused `AIR_V128` SIMD compilation as trains.

---

## Architecture

AIRPL deliberately avoids building a second standalone SSA IR. It lowers directly from a flat AST into canonical `AirFunction` loops compiled by `air_compile_detailed()`:

```
UTF-8 / ASCII source
  │
  ▼  parse.c
Flat AplAst (contiguous node slab, zero linked lists; Dyalog trains + dfns)
  │
  ├──► air_jit.c (Fused Domain Planner + Direct AirFunction Emitter)
  │      • Expands trains, ⍨, ∘, and dfn args inline into a flat AplDag (<=64 nodes)
  │      • Deduplicates leaf pointers and expressions (same-domain CSE)
  │      • Proves I64 overflow safety from lazy AplBuf [lo, hi] bounds
  │      • Emits register-SSA AIR_V128 SIMD (AIR_V128_LOAD/STORE/LANE_RR/SPLAT_RR)
  │        for contiguous F64/I64 maps, fast reductions, and rank-cell 2D loops
  │      • Uniform 6-reg ABI: kernel(dst, ptrs, strides, n, m, k) with
  │        param_restrict[0]=1 and cir_frame_private=1
  │      • Caches W^X native code in a flat open-addressed table + 32-bit Bloom filter
  │        keyed strictly by DAG topology + element types (never array extents)
  │
  └──► eval.c + array.c (Dyalog Reference Evaluator & Runtime)
         • Ground-truth differential oracle for every JIT kernel
         • Handles tiny arrays (< 64 elems), overflow replay, general rank/outer,
           stable grade (AIR_DEFINE_SORT, zero qsort), and dyadic X⍳Y (flat
           open-addressed hash table + 32-bit blocked Bloom filter)
```

### Fused Kernel Classes

1. **`KERN_MAP`**: arbitrary pointwise DAGs, trains, dfns, scalar broadcasts (`AIR_V128_SPLAT_RR` hoisted out of the loop), and zero-copy 1D strided views. Contiguous `F64`/`I64` maps run **2-wide SSE2 `AIR_V128`** even in strict mode (100% IEEE-754 bit-exact) with a scalar tail for odd lengths.
2. **`KERN_REDUCE`**: fused map-reduce (`+/ A×B`, `A (+/ (×⍨ -)) B`, `+/ A>B`, `⌊/`, `⌈/`, `-/`). Strict mode preserves exact right-fold order; `--fast` emits 2-wide `AIR_V128` vector accumulation with a 16-byte private frame-slot horizontal merge at loop exit.
3. **`KERN_SCAN`**: fused associative prefix scans (`+\ (I × 2)`, `⌊\ X`, `⌈\ X`).
4. **`KERN_COMPRESS`**: single-pass push-fused branchless filter (`(A > B) / (A + B × C)` — never materializes `bool[]` or temporary result arrays).
5. **`KERN_MATMUL`**: dense 2D `A +.× B` supporting arbitrary signed byte strides (zero-copy `A +.× ⍉B`).
6. **`KERN_RANK_RED2D`**: rank-cell fused 2D row reduction (`+/⍤1 M`, `⌊/⍤1 M`, `+/ M`) in a single 2D loop nest (zero intermediate cell views; V128 SIMD along rows in `--fast`).
7. **`KERN_RANK_MAP2D`**: rank-cell fused 2D row broadcast (`V (+⍤0 1) M`, `M (×⍤1 0) V`) hoisting `V[r]` via `AIR_V128_SPLAT_RR` once per row and running a 2-wide `AIR_V128` inner loop over columns (bit-exact in strict mode).

### Declarative Idiom Rule Compiler (`apl/idioms.rules`)

Modeled after `AIRRules`, [`tools/gen_apl_idioms.py`](../tools/gen_apl_idioms.py) compiles [`apl/idioms.rules`](idioms.rules) into a zero-allocation, flat `switch`-dispatched C matcher ([`apl/idioms_gen.h`](idioms_gen.h), verified up-to-date by CTest `air_apl_idioms_current`). Recognized APLcart/Dyalog idioms receive asymptotic upgrades:

- `Y[⍋Y]` / `Y[⍒Y]` → direct in-place `AIR_DEFINE_SORT` (zero permutation array / gather)
- `⊃⍒Y` / `↑⍒Y` / `⊃⍋Y` / `↑⍋Y` → `O(n)` single-pass argmax / argmin (vs `O(n log n)` grade)
- `((Y⍳Y)=⍳≢Y)/Y` → `O(n)` flat open-addressed hash + 32-bit Bloom unique/nub
- `(X⍳Y)<≢X` / `(X⍳Y)≤≢X` / `∨/ Y∘.=X` → `O(n+m)` Bloom-filtered membership (eliminating `O(n·m)` outer products)
- `+/ ∧\ B` → `O(k)` early-exit leading-ones count on canonical `bool` vectors
- `∧/ X cmp Y` / `∨/ X cmp Y` → short-circuiting single-pass comparison
- `⌊ 0.5 + X` → single-pass nearest-integer round; `+/ 0 = d | X` → single-pass divisibility count; `X ⋆ 2` → V128 `X × X`

### Readable Whitney-Inspired C Macro DSL (`apl/apl_dsl.h`)

Array runtimes repeat the same structural patterns everywhere (shape loops, strided indexing, `AplElem` dispatch, status propagation, refcount-1 ownership checks, and tolerant comparisons). Rather than obscuring C behind single-letter macro soup, [`apl/apl_dsl.h`](apl_dsl.h) captures the productive core cleanly and is used throughout `apl/*.c`:

- **Variadic counted loops & bounds**: `DO(n, ...)`, `DOK(k, n, ...)`, `DO_RANGE(k, lo, hi, ...)`, `DO_REV(n, ...)`, `FOR_RANK(a, ...)`, `MIN2`/`MAX2`/`SWAP_T`, `APL_OFF`, `APL_OFF_BCAST`.
- **Typed accessors & ownership predicates**: `PTR_*`/`AT_*` for all 8 element types, `IS_SCALAR`/`IS_VEC`/`IS_MAT`/`IS_INT`/`IS_EXACT_INT`/`IS_NUM`, and `IS_OWNED(a)` (refcount-1 exclusive contiguous ownership for zero-allocation in-place mutation).
- **Error & domain guards**: `TRY(...)`, `TRY_OR(expr, ...)`, `CHECK`, `CHECK_OOM`, `CHECK_DOMAIN`, `CHECK_LENGTH`, `CHECK_RANK`, `CHECK_FINITE`.
- **Single source of truth element table**: `APL_ELEM_X(X)` drives `apl_elem_size()`, `apl_elem_name()`, and dispatch for all 8 representations (`BOOL`, `I64`, `F64`, `C128`, `CHAR`, `BIG`, `BIGF`, `BOX`).
- **Typed element loop generators**: `APL_MAP_F64`, `APL_ZIP_F64`, `APL_ZIP_C128`, `APL_ZIP_BIGF`, plus inline `⎕CT` and `AplC128` math helpers.

### Data Types, Smart Memory Reuse, Upfront Type Inference & Tiered AIR JIT

| `AplElem` | Storage | Notes |
|---|---|---|
| `APL_BOOL` | `uint8_t` (1B) | Canonical `0`/`1`, JIT & V128 |
| `APL_I64` | `int64_t` (8B) | Lazy `[lo, hi]` interval proofs for zero-overhead overflow-safe JIT |
| `APL_F64` | `double` (8B) | 2-wide SSE2 `AIR_V128` SIMD + inline `⎕CT` comparison in AIR JIT |
| `APL_C128` | `{double re, im}` (16B) | `3J4` literals, `+` conjugate, `\|` real magnitude, `¯1⋆0.5→0J1`, `⍟¯1→0Jπ` |
| `APL_CHAR` | `uint32_t` (4B UTF-32) | `'a'` rank-0 scalar, `''` space-fill prototype, UTF-8 printing, direct idiom sort |
| `APL_BIG` | refcounted `AplBig*` | Pure-C base-`2^32` integers (Karatsuba multiply + Knuth Alg D divmod, zero external libs); exact `BIG÷BIG` squeezes back to `I64` when divisible |
| `APL_BIGF` | refcounted `AplBigFloat*` | Pure-C arbitrary-precision binary float (256-bit default, Cody-Waite `exp`, Newton `sqrt`, exact `pow`/`div`); auto-promoted on `F64` overflow (`1e308 × 10`, `⋆ 1000`, `2.0 ⋆ 2000`) |
| `APL_BOX` | nested `AplArray` | `⊂`, `⊃`, `≡`, ragged `f¨`, Dyalog stranding `(1 2) (3 4 5)`, scalar pervasion, auto-unboxing when homogeneous simple scalars, Unicode `┌───┬───┐` box printing |

- **Apter/Co-dfns flat tree storage**: `AplAst` and `AplDag` are flat contiguous index-addressed slabs (zero heap-chased tree pointers).
- **Per-line memory planning + O(1) size-class buffer pool + refcount-1 in-place reuse**: Before executing a statement, `apl_infer_expr()` estimates element type, bit-width, overflow, and peak working-set bytes (Star `ε(s)` shape-size algebra), pre-warming `AplCtx.pool` (flat 20×8 power-of-2 slabs `64B..32MB`, zero linked lists). Exclusively owned temporaries (`IS_OWNED(a)` / `refs == 1`, ngn/k & J `ACIPISOK` style) mutate their buffer **in place** via `apl_alloc_reuse()`.
- **Auto-unboxing & type squeezing (`apl_squeeze`)**: Automatically narrows `APL_BIG → I64 → BOOL` when values fit in 64 bits and unboxes `APL_BOX` arrays of compatible simple scalars back to flat dense storage so downstream ops stay on the V128 JIT path.
- **AIR Multi-Tier JIT (`air_tier_compile`)**: Kernels compile directly through AIR's `T0 → T1 → T2` tiered JIT with strict W^X `RW→RX` pages (`t0_threshold=2`, `t1_threshold=6`, `direct_patch=1`); workloads `>= 4096` elements promote straight to `T2` so huge vectors never incur T0/T1 overhead.

### Key Data-Structure Choices

- **Zero linked lists**: `AplAst`, `AplDag`, `AplDfnFrame` stack, workspace bindings, compiled kernel cache, REPL history, and dyadic `X ⍳ Y` lookup table are all flat contiguous arrays or power-of-2 open-addressed tables.
- **32-bit blocked Bloom filters**: workspace lookups, kernel cache lookups, and dyadic `X ⍳ Y` probes check a 32-bit Bloom word before touching the open-addressed table.
- **Zero `qsort`**: `⍋` and `⍒` instantiate `AIR_DEFINE_SORT` (Powersort + Driftsort + branchless odd-even networks) for deterministic, strictly stable sorting.

---

## Divergences from Dyalog APL

AIRPL covers Dyalog's array core, trains, dfns, `⎕CT`, strings, complex numbers, automatic bignums, and nested/boxed arrays while intentionally diverging in a few well-defined ways:

1. **Default `⎕IO ← 0`**: index origin defaults to `0` (matching C/AIR indexing); switch to Dyalog's `1` anytime with `--io=1` or `]io 1`.
2. **Automatic arbitrary-precision integers (on by default)**: `I64` overflow in `+`, `-`, `×`, and non-negative integer `⋆` promotes transparently to exact base-`2^32` bignums (`APL_BIG`) rather than losing precision in `F64` (e.g. `fact 50` and `2 ⋆ 128` are exact). Pass `--no-bignum` or `]bignum` for Dyalog's `I64 → F64` promotion.
3. **Dense JIT boundary**: AIR JIT compiles `BOOL`/`I64`/`F64` kernels (including inline `⎕CT` tolerant `F64` comparisons!) natively to machine code; `C128`, `CHAR`, `BIG`, and `BOX` arrays seamlessly dispatch through the reference runtime and compiled idioms (`'banana'[⍋'banana']` still hits the direct `uint32_t` `AIR_DEFINE_SORT` idiom).
4. **Strict finite `F64`**: operations producing `NaN` or `±Inf` raise `DOMAIN ERROR` in default/strict modes; OOP classes, namespaces, and `⎕`-system I/O remain out of scope for this prototype.
5. **ASCII spellings alongside UTF-8**: lowercase keywords (`iota`, `rho`, `tr`, `rev`, `tally`, `grade`, `gradedown`, `rank`, `self`, `beside`, `box`, `match`, `zilde`, etc.) are reserved as primitive/operator spellings so the language is comfortable to type on any keyboard without J digraphs. Inside `{ ... }`, `w`/`omega`, `a`/`alpha`, and `rec`/`del` alias `⍵`, `⍺`, and `∇` without shadowing global `a`/`w` variables outside dfns.
6. **Guarded V128 division (`÷`)**: pointwise and rank-cell `÷` runs on 2-wide SSE2 `divpd` by default; any zero divisor produces IEEE `NaN` (`0÷0`) or `±Inf` (`x÷0`), which the post-kernel finiteness check catches and replays on `eval.c` for exact Dyalog `0÷0=1` or `DOMAIN ERROR`.
