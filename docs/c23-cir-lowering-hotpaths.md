# C23 CIR→AIR: cheap admission facts

Base: `0d182e3a8bc719050c435356e66d70856c37baae`.
The typed CIR producer and AIR representation remain unchanged.

`prepare()` already visits every CIR definition, including effect-only
instructions. During that walk it can cheaply record three necessary (not
sufficient) conditions for existing uncommon lowerers:

- Wide integer lowering reads only the instruction's explicit type and the
  types of its two CIR operand definitions. Native wide integers are 65–128
  bits; the typed LLVM i128 subset is contained in that range. If no such type
  occurs anywhere in the function, neither wide handler can accept an
  instruction. Other targets retain their existing lowering paths.
- The alignment-sensitive register-return use walk only sets a flag on a
  result already designated an over-aligned register return. If there are no
  such results, skip that walk's work but retain every other use analysis.
- The result-home storage planner requires a memory-returning function or
  call, or an eligible direct SysV INTEGER pair call. The original memory-only
  admission was extended when pair-result forwarding was integrated. The same
  `pair_result_call` predicate is shared by admission and the planner, so neither
  route bypasses its actual alias/escape, ABI, debug or control-flow checks.

The facts do not classify unknown source values, remove loads/stores, change
the call ABI, alter debug locations or add special cases for particular
projects. Wide stores have no SSA result ID, so the presence test is outside
the definition-ID guard.

## Real corpus admission measurement

The census and timings below concern the original memory-only baseline and
its independently tested gate; see `c23-combined-hotpaths.md` for the final
combined measurement including pair results and direct ELF streaming.

Instrumented baseline (existing lowering decisions) linked against the same
objects as the exact GCC-built release compiler, on CPU 12. Each of the 183
original object files matched the instrumented build byte for byte. The
corpus has 19,531 translated function instances (including retrials, not
19,531 unique source functions) and 5,727,408 visited CIR instructions.

| Corpus | Function instances | Instructions | No wide-int function | No aligned register return | No memory return |
|---|---:|---:|---:|---:|---:|
| Git 40 TUs | 4,549 | 663,810 | 100% | 100% | 99.73% |
| CPython 16 TUs | 4,523 | 762,595 | 100% | 100% | 98.47% |
| GNU libiberty 65 TUs | 544 | 101,253 | 100% | 100% | 97.18% |
| AIR historical selfhost 56 TUs | 7,579 | 3,642,568 | 98.14% | 99.63% | 86.48% |
| Six library TUs | 2,336 | 557,182 | 99.34% | 99.70% | 100% |

Percentage columns are instruction-weighted function-presence counts, not
counts of actual executed calls to the cold paths (several earlier lowering
exits already bypass those paths). Only 2,219 visited instructions themselves
had wide integer types; the corpus had 138 over-aligned register-return
candidates and 1,173 memory-return calls.

## Matched release timing

Three randomized A/AA/B triplets for every TU (1,647 successful invocations);
all 549 triplets had identical object hashes. Native driver, integrated
assembler, `-O2 -c`, fixed source/flags and source date epoch. The timing
process was serialized with the Chopped timing lock; CPU 13 was not used.
Total CPU and wall are sums per arm; peak RSS uses the max process high-water
mark, not the sum of per-TU peaks. These are compiler measurements, not
runtime speedups: the executable-producing objects are unchanged.

| Corpus | Median CPU delta | Median wall delta |
|---|---:|---:|
| Git | −0.681% | −0.688% |
| CPython | −0.902% | −0.848% |
| libiberty | −0.206% | −0.216% |
| Historical AIR selfhost | −0.366% | −0.353% |
| SQLite/Lua/zlib/xxhash/minimp3/cJSON | −0.758% | −0.771% |
| All 183 TUs | −0.519% | −0.519% |

Whole-arm CPU deltas: −0.553%, −0.519%, −0.449%. Matched A/A
deltas: −0.043%, −0.278%, −0.018%. Peak RSS median +0.70% (small
allocator variation; no memory claim). Libiberty had one +1.60% round
on a short workload. This is a small, repeatable compile-time gain, not
a reason to disable any accepted transformation.

Chopped receipts: `~/workspace/air-bench/runs/cir-hotpaths-0d182e3a`;
`profile.jsonl`, `timing.jsonl`, `run.py`, `build.py`,
`instrumented-gates.patch`, `summary.py`. The timing candidate binary
SHA-256 was
`7006183ce674fc0100378c8ecdde5714f6fb15cb577b9f528b12999377653069`.
