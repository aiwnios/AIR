# AIRPL — Dyalog-Referenced APL on AIR

`apl/` is a Dyalog-referenced APL implementation built directly on top of **AIR** (`libair.a`), parallel to `c23/`.
It pairs **Dyalog APL semantics (`⎕IO ← 1`, `⎕CT ← 1e¯14`), trains, dfns, `⎕←` output, 1-bit packed booleans, narrow integer storage (`I8`–`I64`), nested/boxed arrays, UTF-32 strings, complex numbers, and zero-dependency automatic bignums/bigfloats (1 GiB adaptive cap)** with **clean ASCII spellings** (zero J digraphs), a **cross-platform interactive UTF-8 terminal REPL (POSIX + Win64 Console)**, **Whitney-inspired C & IR DSLs (`apl/apl_dsl.h`, `apl/air_dsl.h`)**, a **compiled 47-idiom APLcart recognizer (`apl/idioms.rules`)**, **lazy dfn pointwise local fusion**, a **Halide-style 2D bit-stencil dfn JIT**, **Coq/Rocq-verified `F64` finiteness bounds (`apl/proofs/`)**, and **portable length-agnostic `AIR_SVEC` SIMD lowering** (x86-64 AVX-512F EVEX.512 + Cross-SSA SIMD, AVX2, SSE2, AArch64 NEON `Q`-registers with `[base, #imm]` & `ld1r.2d`, RV64, and Wasm64 Relaxed SIMD) without introducing a second SSA IR.

---

Compatibility coverage, known gaps, and evaluation-order modes are listed in
[COMPATIBILITY.md](COMPATIBILITY.md). See also [bracket indexing and named-array updates](INDEXING.md), [supported Dyalog/Extended functions and operators](EXTENDED.md), [offline APLcart search](APLCART.md) and [optional typed native calls](FOREIGN.md).

## Quick Start

From an AIR build directory (e.g. `build/`):

```bash
cmake --build build --target airpl test_air_apl test_air_svec -j
./build/airpl                              # interactive UTF-8 REPL
./build/airpl -e '+/ iota 100'             # one-shot expression
./build/airpl --stats script.apl           # print JIT, SIMD, pool, and idiom counters
./build/test_air_svec                      # multi-ISA AIR_SVEC + AVX-512F/AVX2/SSE2/NEON/Wasm64 suite
./build/test_air_apl apl/tests/*.apltest   # run each fixture in reference, JIT, and strict-FP modes
python3 tools/bench_apl_cross.py --arch x64 --airpl ./build/airpl --cbqn ~/devel/CBQN/BQN
```

### CLI Flags & REPL Meta-Commands

| Flag / Command | Effect |
|---|---|
| *(default)* / `--dyalog-fold` / `]strict` / `]dyalog-fold` | Checked arithmetic. Simple numeric vector sums and products follow Dyalog's left-to-right order, including `+⌿` and `×⌿`; other kernels retain their existing policy. |
| `--unordered-fold` / `]unordered-fold` | Checked throughput policy from earlier builds: SIMD regrouping and fused multiply-add can change rounded results. |
| `--strict-fp` / `]strict-fp` | Legacy scalar right-to-left FP reduction order, not Dyalog's special rule for bare simple-vector sums/products. |
| `--fast` / `]fast` | Opt-in wrapping `I64`, hoisted `1/s` reciprocals, and unchecked FP finiteness |
| `--no-idioms` / `]idioms` | Toggle compiled 47-rule APLcart/Dyalog idiom recognizer (default `on`) |
| `--cross-ssa` / `--no-cross-ssa` / `]cross-ssa` | Toggle AIR Cross-SSA SIMD codegen (default `on` on x86-64 SysV & AIR Tier-2+) |
| `--ref` / `]ref` / `]jit` | Toggle between scalar reference oracle and AIR JIT |
| `--io=0` / `--io=1` / `]io 0\|1` / `⎕IO ← 0\|1` | Set index origin `⎕IO` (default **`1`**, matching Dyalog APL) |
| `--ct=<val>` / `]ct <val>` / `⎕CT ← <val>` | Set comparison tolerance `⎕CT` (default `1e¯14`, matching Dyalog; `0` = exact IEEE) |
| `--no-bignum` / `]bignum` | Toggle automatic `I64 → BIG` and `F64 → BIGF` arbitrary-precision promotion (default `on`) |
| `--prec=<bits>` / `]prec <bits>` | Set arbitrary-precision `APL_BIGF` mantissa precision in bits (default `256` ≈ 77 digits) |
| `--no-tiered` / `]tiered` | Toggle AIR's `T1 → T2 → T3` tiered JIT (default `on`) |
| `]bench [N] <expr>` | Parse once, warm up once, time `N` iterations, and print median / min / mean ms |
| `]type <expr>` | Print upfront inferred type, `[lo..hi]` range, bit-width, overflow flags, and working-set byte estimate |
| `]autoconv` | Toggle automatic ASCII keyword → APL glyph conversion on Space in the REPL (default `on`) |
| `--stats` / `]stats` | Print JIT compile counts (`t1`/`t2`/`t3`), hits, SIMD runs, rank runs, pool hits, idiom hits, and compile time |
| `Ctrl-G` / `Ctrl-R` in palette | Search 30 verified APLcart examples/templates; Enter or Tab inserts without execution. Inside the palette Ctrl-R switches to the read-only catalogue covering all 3,770 source row IDs; it never inserts or executes references. |
| `--ffi ALIAS /absolute/library SYMBOL SIGNATURE` | Register a trusted fixed-signature scalar native function at startup (optional native POSIX libffi build only). |
| `Ctrl+?` / `F1` / `Alt+?` / `]help` | Pop up the boxed quick-reference card in the REPL |

### Interactive REPL Experience

When running in a TTY, `airpl` provides a raw-mode UTF-8 line editor:

- **Live ASCII → APL glyph conversion**: typing exact ASCII keywords followed by `Space` converts them in place (`iota ` → `⍳ `, `rho ` → `⍴ `, `table ` → `⍪ `, `in ` → `∊ `, `grade ` → `⍋ `, `rank ` → `⍤ `, `quad ` → `⎕ `, `<- ` → `← `, `<= ` → `≤ `, `o. ` → `∘. `, etc.). Toggle anytime with `]autoconv`.
- **Fuzzy + prefix symbol suggestions**: as you type any ASCII word or fragment (e.g. `gra`, `sort`, `tab`, `quad`), a live ranked bar immediately below the prompt shows matching APL glyphs and their monadic/dyadic roles. Press **`Tab`** to replace the current token with the top match.
- **Live ISA & status bar**: shows the active mode, `⎕IO`, `⎕CT`, detected SIMD backend (`AVX-512F`, `AVX2`, `SSE2`, `NEON`, `RV64`), bignum state, and a right-aligned `Ctrl+? help · Tab→glyph` hint.
- **Non-TTY fallback**: redirected pipes and scripts bypass raw terminal mode cleanly.

---

**Checked numeric fusion.** An overflowing F64 intermediate must be promoted
(or produce a DOMAIN error with bignum disabled) before a consumer can mask
it. The JIT checks potentially masking DAGs before running them, using
conservative magnitude bounds from current leaf data; if proof fails, it
materializes the intermediate using the normal evaluator. The ordinary
unmasked pointwise loop does not need an additional input scan and still
checks the final buffer. Checked pointwise maps use separately rounded
multiply/add in vector lanes and cleanup lanes; explicit `--fast` may
contract them. Ordinary primitive sums/products on simple numeric vectors
follow left-to-right order. For binary64 sums, the [exact-grid proof](proofs/ExactSum.md)
may permit SIMD when every accepted result is identical, not merely close.
Otherwise contiguous F64 reductions use one ordered accumulator. The explicit
`--unordered-fold` option restores checked throughput mode. General inner
products and other qualified forms have separate rules.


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
| `<` `≤` `=` `≥` `>` `≠` | `<` `<=` `=` `>=` `>` `!=` | — | `⎕CT`-tolerant boolean (`0`/`1`) comparison (packs into 1-bit `APL_BIT` for bulk arrays) |
| `∧` `∨` | `and` `or` | — | boolean AND / OR (64-bit wordwise on `APL_BIT`) |
| `~` | `not` | boolean NOT (64-bit wordwise on `APL_BIT`) | — |
| `¯` | `¯` | negative numeric literal (`¯3.5`, `1e¯4`) | — |

### Structural, Selection, Grade & Index-Of

| UTF-8 | ASCII | Monadic (`f Y`) | Dyadic (`X f Y`) |
|---|---|---|---|
| `⍴` | `rho` | shape vector (`I64`) | reshape (zero-copy if contiguous & equal count; cyclic fill otherwise) |
| `⍳` | `iota` | index generator (`⎕IO .. ⎕IO+Y-1`) | **Index-Of** (`X ⍳ Y`: first index of each `Y` in rank-1 `X`, or `≢X+⎕IO` if absent) |
| `,` | `,` | ravel to 1D (zero-copy if contiguous) | catenate along last axis |
| `⍪` | `table` | table (ensure rank ≥ 2, e.g. `N` → `N×1`) | catenate along first axis (stack rows) |
| `∊` | `in` | enlist (flatten nested/multi-dim array to 1D) | membership (`X ∊ Y`, Bloom-accelerated `O(n+m)`) |
| `⍉` | `tr` | reverse axes (zero-copy view) | permute axes or take generalized diagonals |
| `⌽` | `rev` | reverse last axis (zero-copy view) | rotate last axis |
| `⊖` | `rev1` | reverse first axis (zero-copy view) | rotate first axis |
| `≢` | `tally` | leading-axis extent (`1` for scalar) | structural not-match |
| `⍋` | `grade` / `gradeup` | stable ascending grade permutation | — |
| `⍒` | `gradedown` | stable descending grade permutation | — |
| `↑` | `take` | first element | take (zero-pads if `|X| > extent`) |
| `↓` | `drop` | — | drop (zero-copy slice when contiguous) |
| `⊃` | `first` | first / disclose (unbox rank-0 `BOX`) | — |
| `⊂` | `box` / `enclose` | enclose (no-op on simple scalars, matching Dyalog) | — |
| `≡` | `match` / `depth` | array nesting depth (`0` scalar, `1` simple, `2+` nested) | deep structural match (`0`/`1`) |
| `⍬` | `zilde` | empty numeric vector (`0 ⍴ 0`) | — |
| `⎕←` / `⎕IO` / `⎕CT` | `quad` | read system variable (`⎕IO`, `⎕CT`) | `⎕←expr` prints and yields `expr` (e.g. `⎕←mat←(1 2 3)(1 2 3)`); assign `⎕IO`/`⎕CT` |
| `'text'` | `'text'` | character scalar (`'a'`) or UTF-32 vector (`'hello'`, `''` escape, `' '` prototype) | — |
| `3J4` | `3J4` | complex scalar/vector literal (`¯1.5J¯2.5`, `0J1`) | — |
| `⊢` / `⊣` | `right` / `left` | identity | return right / left argument |
| `Y[I]` | `Y[I]` | — | 1D/major-cell indexing (`⎕IO`-adjusted) |
| `←` | `<-` | — | bind array, train, or dfn |
| `⋄` | `;` | — | sequential statement separator |
| `⍝` | `//` | — | line comment |

### Operators, Dyalog Trains & Dfns

| UTF-8 | ASCII | Meaning |
|---|---|---|
| `f/` / `f⌿` | `f/` | reduce along last / first axis |
| `M / Y` / `M ⌿ Y` | `M / Y` | replicate / compress when left operand is an array |
| `f\` / `f⍀` | `f\` | prefix scan along last / first axis (`+\` uses AVX2 `AIR_SVEC` widening scan) |
| `f⍨` | `f self` | monadic selfie `Y f Y`; dyadic commute `Y f X` |
| `f¨` | `f each` | apply `f` across elements |
| `f.g` | `f.g` | inner product (`A +.× B` dense tiled 2D matmul) |
| `∘.g` | `o.g` | outer product (`A ∘.+ B`, flat numeric fast path) |
| `f⍤r` | `f rank r` | Dyalog rank operator (`V (+⍤0 1) M`, `+/⍤1 M`) |
| `f∘g` / `A∘f` / `f∘B` | `beside` | Dyalog beside composition and curried left/right binding |

Dyalog trains group right-to-left (`(f g)` atop, `(f g h)` fork, `(A g h)` A-train, N-trains). Dfns (`{ ... }`) support `⍵`/`w`, `⍺`/`a`, `∇`/`rec`, guards (`cond : expr`), default left args (`⍺ ← val`), and lexical local bindings (including shadowing `w`/`a` cleanly when assigned locally).

---

## Architecture

AIRPL lowers directly from a flat slab-indexed AST into canonical `AirFunction` loops via the Whitney IR DSL ([`apl/air_dsl.h`](air_dsl.h)) and compiles them through AIR's `T1 → T2 → T3` tiered JIT (`air_tier_compile_ex`) with zero intermediate SSA IR:

```
UTF-8 / ASCII source
  │
  ▼  parse.c
Flat AplAst (contiguous node slab, zero linked lists; Dyalog trains + dfns)
  │
  ├──► idioms.c + idioms_gen.h (47 compiled APLcart/Dyalog rules from idioms.rules)
  │
  ├──► air_jit.c (Fused Domain Planner + Halide Bit-Stencil + AIR_SVEC Emitter)
  │      • Expands trains, ⍨, ∘, dfn args, and lazy pointwise dfn locals inline into AplDag
  │      • Pre-evaluates pure-scalar subexpressions inside vector DAGs once (never
  │        speculating on pure-scalar roots) and deduplicates leaves/nodes via CSE
  │      • Emits portable length-agnostic AIR_SVEC ops (SVL/SLD/SLD_W/SST/SSPLAT/
  │        SLANE/SFMADD/SRED/SCMPM) lowered by include/air/block_svec.h to:
  │          - x86-64 AVX-512F (EVEX.512 ZMM, VL=8 F64) + Cross-SSA SIMD + VEX.128/vzeroupper hygiene
  │          - x86-64 AVX2+FMA3 (YMM, VL=4 F64 / VL=8 I32 widening scan)
  │          - x86-64 SSE2 (XMM, VL=2 F64)
  │          - AArch64 NEON register-SSA Q-registers (VL=2 F64, [base, #imm12*16], ld1r.2d, fmla)
  │          - RV64 scalar VL=1 (fmadd.d + Brent-Kung 4-wide scan), Wasm64 Relaxed SIMD
  │      • Compiles monadic 2D APL_BIT stencil dfns using Halide PartitionLoops +
  │        RotateRegisters + Wallace 3:2 CSA + direct bit-plane predicates
  │      • Caches W^X native code in a flat open-addressed table + 32-bit Bloom filter
  │        keyed strictly by DAG topology + element types (never array extents)
  │
  └──► eval.c + array.c + bignum.c (Dyalog Reference Oracle & Runtime)
         • Ground-truth differential oracle for every JIT kernel and idiom
         • 1-bit packed APL_BIT + narrow I8/I16/I32 storage + cached APL_FL_F64_BOUND
           (Coq/Rocq-verified in apl/proofs/) + range-bitset nub & counting sort
         • Flat numeric eval_outer, stable grade (AIR_DEFINE_SORT, zero qsort), and
           Bloom-filtered dyadic X⍳Y / X∊Y
```

### Fused Kernel Classes (`apl/air_jit.c`)

1. **`KERN_MAP`**: arbitrary pointwise DAGs, trains, dfns, hoisted scalar splats, hoisted `1/s` reciprocals (fast-math), 4×-unrolled pointer-stepped `AIR_SVEC` loops (folding `[ptr + 1x/2x/3x]` displacements), O(1) `APL_FL_F64_BOUND` finiteness elision, and zero-copy strided views.
2. **`KERN_REDUCE`**: fused map-reduce (`+/ A×B`, `A (+/ (×⍨ -)) B`, `+/ A>B`, `⌊/`, `⌈/`, `-/`) with ordered scalar F64 vector folding by default, four accumulator `AIR_SVEC` FMA loops under the throughput policy, and a right fold in `--strict-fp`.
3. **`KERN_SCAN`**: AVX2 `AIR_SVEC` widening SIMD prefix scan (`SLD_W` `vpmovsx{bd,wd,dq}` + `AIR_LANE_SCAN_ADD` + `AIR_LANE_SPLAT_LAST`) for `+\` over narrow/wide integers, plus general scalar fused scans.
4. **`KERN_COMPRESS`**: 2×-unrolled bottom-tested `AIR_SVEC` compare-mask filter (`SCMPM`) supporting exact Dyalog `⎕CT` tolerance (`tol = ct × max(|a|, |b|)`) with all-false skip and all-true vector copy fast paths.
5. **`KERN_MATMUL`**: 4-row × `VL` register-blocked `i-j-k` microkernel for dense `A +.× B` supporting arbitrary signed byte strides (zero-copy `A +.× ⍉B`).
6. **`KERN_RANK_RED2D` / `KERN_RANK_MAP2D`**: rank-cell fused 2D row reduction (`+/⍤1 M`, `+/ M`, 4 pointer-stepped accumulators) and row broadcast (`V (+⍤0 1) M`) via `AIR_SVEC`.
7. **`KERN_RUN_STARTS`**: portable `AIR_SVEC` compare-mask (`SCMPM(NE)`) + branchless `ctz` boundary emitter paired with Bentley-Yao adaptive-hint galloping for sorted integer run-length histograms.
8. **`KERN_STENCIL_BIT`**: Halide-style 2D bit-stencil dfn compiler (`life`, `maj4`, arbitrary 2D toroidal cellular automata / morphological filters over packed `APL_BIT` matrices) using 3-region `PartitionLoops`, 3-row `RotateRegisters`, Wallace 3:2 CSA bit-plane adders, and direct bitwise predicate lowering.

### Declarative Idiom Rule Compiler (`apl/idioms.rules` — 47 Rules)

[`tools/gen_apl_idioms.py`](../tools/gen_apl_idioms.py) compiles [`apl/idioms.rules`](idioms.rules) into a flat, zero-allocation `switch`-dispatched C matcher ([`apl/idioms_gen.h`](idioms_gen.h), verified by CTest `air_apl_idioms_current`), covering:

- **Sort & top-1**: `Y[⍋Y]` / `Y[⍒Y]` (counting sort on bounded narrow ints, `AIR_DEFINE_SORT` otherwise); `⊃⍒Y` / `↑⍒Y` / `⊃⍋Y` / `↑⍋Y` (`O(n)` argmax/argmin).
- **Unique & membership**: `((Y⍳Y)=⍳≢Y)/Y` (range-bitset for bounded ints, open-addressed hash + Bloom otherwise); `(X⍳Y)<≢X`, `(X⍳Y)≤≢X`, `∨/ Y∘.=X`.
- **Partition boundaries & where**: `(1 , (1↓X) ≠ ¯1↓X) / ⍳≢X` (`run_starts` via `KERN_RUN_STARTS` + Bentley-Yao galloping); `(1↓P,N)-P` (`diff_with_end` zero-alloc run-length diffs); `1 , (1↓X) ≠ ¯1↓X` (`run_mask` SWAR packed `APL_BIT`, also fused through single-use lazy dfn locals into `where`); `M / ⍳≢X` & `M / ⍳N` (`ctzll` on `APL_BIT`).
- **Quantifiers, counts & masked reductions**: `+/ ∧\ B` (leading ones); `∧/ (¯1↓X) ≤ 1↓X` / `≥` / `=` (`O(1)` via `APL_FL_ASC`/`DSC` metadata or `O(n)` early-exit); `∧/ X cmp Y` & `∨/ X cmp Y`; `+/ X cmp Y` (zero-alloc mixed scalar-vector counts); `≢ (M / V)` (popcount); `+/ (M / V)` (zero-alloc masked sum); `⌊ 0.5 + X`; `+/ 0 = d | X`.

### Data Types & Memory Management

| `AplElem` | Storage | Notes |
|---|---|---|
| `APL_BIT` | 1 bit/elem (`uint64_t` words) | Bulk comparisons & logic (`∧`, `∨`, `~`, Halide bit-stencils, `ctzll`/`popcount`) |
| `APL_BOOL` | `uint8_t` (1B) | Small/scalar canonical `0`/`1` |
| `APL_I8` / `I16` / `I32` / `I64` | 1B / 2B / 4B / 8B | Range-proven narrow storage with lazy `[lo, hi]` bounds & `APL_FL_ASC`/`DSC` flags |
| `APL_F64` | `double` (8B) | `AIR_SVEC` SIMD + inline `⎕CT` comparison |
| `APL_C128` | `{double re, im}` (16B) | `3J4` literals, conjugate, magnitude, `¯1⋆0.5→0J1`, `⍟¯1→0Jπ` |
| `APL_CHAR` | `uint32_t` (4B UTF-32) | `'a'` scalar, `''` space-fill prototype, UTF-8 printing |
| `APL_BIG` | refcounted `AplBig*` | Pure-C base-`2^32` bignums (Karatsuba + Knuth Alg D + binary-splitting `×/` product tree + divide-and-conquer decimal print, 4 MiB fast-path + 1 GiB adaptive cap with exact OOM reporting; `×/⍳100000` in ~30 ms) |
| `APL_BIGF` | refcounted `AplBigFloat*` | Pure-C arbitrary-precision binary float (256-bit default) |
| `APL_BOX` | nested `AplArray` | `⊂`, `⊃`, `≡`, ragged `f¨`, stranding, scalar pervasion, auto-unboxing |

- **O(1) size-class slab pool + refcount-1 in-place reuse**: `AplCtx.pool` (flat 20×8 power-of-2 slabs `64B..32MB`, zero linked lists) serves fresh allocations in ~15ns without hitting `malloc`/`free`, while `IS_OWNED(a)` (`refs == 1`) reuses buffers in place where safe.
- **Tiered AIR JIT (`T1 → T2 → T3`)**: Uses AIR's x64 `FAST` scheduler across `T1..T3` (bypassing interpreted T0), promoting large kernels directly to `T3`.

### Cross-Architecture Performance Snapshot (vs CBQN & KX kdb+ 5.0, Verified Checksums)

Reproducible via [`tools/bench_apl_cross.py`](../tools/bench_apl_cross.py) across 12 workloads (SAXPY, Dot Product, Sq-L2 Dist, Prefix Sum `+\`, Row-Sums `+/`, Matmul `+.×`, Filter `m/v`, Sort/Grade, Nub/Unique, Histogram/Runs, OLS + R², Game of Life `10×(64×64)`):

| Architecture | Backend | Geomean vs CBQN | Geomean vs KX kdb+ 5.0 | Wins | Highlights |
|---|---|---:|---:|---:|---|
| **x86-64** (native) | AVX-512F ZMM + Cross-SSA SIMD | **8.64×** | **6.69×** *(4.56× excl. Life)* | **12/12** | Matmul **23.8×** CBQN / **3.06×** kdb+, OLS **14.6×** / **4.62×**, SAXPY **12.4×** / **1.67×**, Dot **7.14×** / **1.06×** (`0.021 ms`) |
| **AArch64** (`qemu-aarch64`) | NEON `Q`-regs + `[base,#imm]` + `ld1r` | **3.25×** | **5.55×** *(3.55× excl. Life)* | **12/12** | Nub **39.9×** / **27.5×**, Life **24.0×**, Hist **10.0×** / **11.4×**, Matmul **2.03×** / **1.33×**, SAXPY **1.59×** / **1.40×** |
| **RV64** (`qemu-riscv64`) | Scalar `VL=1` + `fmadd.d` + `tree4` | **2.91×** | — | **12/12** | Nub **25.7×**, Life **10.3×**, Hist **7.08×**, Filter **2.70×**, Matmul **2.25×**, Dot **1.72×**, SAXPY **1.64×** |

---

## Divergences from Dyalog APL

1. **Automatic arbitrary-precision integers (on by default)**: `I64` overflow in `+`, `-`, `×`, `×/`, and non-negative integer `⋆` promotes transparently to exact `APL_BIG` (`×/⍳100000` and `2 ⋆ 128` are exact; runaway allocations report exact MB needed vs the 1 GiB adaptive cap). Pass `--no-bignum` or `]bignum` for Dyalog's `I64 → F64` promotion.
2. **Dense JIT boundary**: AIR JIT compiles `BOOL`/`I8..I64`/`F64` kernels (plus `APL_BIT` 2D bit-stencils) natively to machine code; `C128`, `CHAR`, `BIG`, `BIGF`, and `BOX` dispatch cleanly through the reference runtime and compiled idioms.
3. **Strict finite `F64`**: `NaN`/`±Inf` raise `DOMAIN ERROR` in default/strict modes; OOP classes, namespaces, and full `⎕`-system file I/O remain out of scope (scalar/array `⎕←`, `⎕IO`, and `⎕CT` are supported).
4. **ASCII spellings alongside UTF-8**: lowercase keywords (`iota`, `rho`, `table`, `in`, `tr`, `rev`, `tally`, `grade`, `rank`, `self`, `beside`, `box`, `match`, `zilde`, `quad`, etc.) work alongside UTF-8 without J digraphs; inside `{ ... }`, `w`/`a`/`rec` alias `⍵`/`⍺`/`∇` unless shadowed by local assignment.
5. **Guarded SIMD division (`÷`)**: pointwise and rank-cell `÷` run vectorized by default; zero divisors produce IEEE `NaN`/`±Inf`, caught by the inline finiteness check and replayed on `eval.c` for exact Dyalog `0÷0=1` or `DOMAIN ERROR`.
