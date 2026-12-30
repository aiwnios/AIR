# Randomized C code-generation corpus
Generate small C functions, compare the unmodified AIR and GCC native objects at `-O2` and `-O3`, and require identical behavior. Intended for x86-64 Linux, Python 3.8+, GCC with UBSan, and GNU binutils. No downloads or Python dependencies.

```bash
python3 bench/codegen-snippets/compare.py \
  --aircc /path/to/aircc --cc gcc --seed 0x62617 \
  --per-pattern 16 --cases 2048 --out /tmp/air-codegen-seed1
```
For an uninstalled AIR strict-stage build, add `--air-include /path/to/source/c23/frontend/include`. Change the seed for holdout cases. The default **compact** parameter list drops unused formals; `--signature fixed` uses the same four incoming arguments for every function to test how each compiler treats dead formals. Only the compiler-visible snippet bodies are measured, never the uniform adapter wrappers used by the oracle.

There are 25 families: generated expression trees, common subexpressions, arithmetic strength reduction, integer division/remainder by nonzero constants, constant/variable rotates, bit extraction/insertion and rearrangement, unsigned narrowing, min/max and selects, unsigned bit-field locals, small structs, indexed loads/stores, constant-size byte copies, fixed/variable bounded reductions, pure helper calls, and reads from a genuine typed bit-field pointer. The pointer-backed family has its own compatible typed signature in both modes: the independent caller initializes the fields of a real struct, not a type-punned integer buffer. Each function gets a SHA-256-derived subseed; adding cases to one family does not perturb the bodies of existing cases. Names reflect ordering in this run. The generator emits unsigned arithmetic with valid shift counts and bounded array indices. Byte copies use disjoint ranges of an initialized array.

The reference is GCC `-O0` with UBSan configured to stop on findings. Each candidate function is compiled in its own compiler’s ordinary TU, linked with the renamed reference and a separate GCC-built harness, and called on the same boundary or deterministic random inputs. Every return value and the full initialized buffer plus canaries are compared directly; printed digests are receipts, not the oracle. Generated functions in a single TU remain independent, except for each function’s own optional static inline helper.

Outputs:
* `snippets.c`, `corpus.jsonl`, `oracle.c`: exact replayable inputs.
* `manifest.json`: seed, flags, compiler identity, object and oracle SHA-256 values.
* `functions.csv`, `categories.csv`: per-function and per-category static counts by tier and compiler. Symbol sizes come from `nm -S`; In-symbol NOP padding is not counted as an instruction. `stack` counts explicit memory operands mentioning RSP/RBP (a **proxy**, not a spill proof); push/pop are counted separately. `mem` excludes address generation. Counts are not dynamic performance or cycle measurements.
* `examples/*.md`: actual generated source and side-by-side native disassembly for a representative upper-quartile gap by static instruction count in each family, not just the single worst outlier.
* `*-oracle.log`, build logs and full `*.asm` are retained.

Each number describes the supplied distribution, not all C programs. For example, an unrolled GCC loop can occupy more static bytes while executing fewer dynamic branches.
