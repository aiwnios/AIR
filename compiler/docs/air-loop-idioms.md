# AIR counted-loop memory idioms

On this experimental branch the AIR loop-idiom pass is **on by default** for
native source compilation (`compiler/include/air/cfg_loop_idiom.h`, entered
through `AirFunction.loop_idioms`). `--no-air-loop-idioms` turns it off and
`--air-loop-idioms` turns it back on; the last flag wins. It is unavailable
with `-O0`, debug information, kernel code model, LLVM output and LTO: an
explicit `--air-loop-idioms` in those modes is an error, while the implicit
default quietly disables itself. The pass runs before the ordinary AIR
optimizer in the x86-64, AArch64/RV64 and s390x entry points.

## Admitted idioms

| Idiom | Rewritten to | Exact form |
| --- | --- | --- |
| Constant fill | `AIR_MEMSET_SMALL` | One `W`-byte store per trip of a constant whose bytes are all equal, `W` in 1/2/4/8 |
| Element copy | `AIR_MEMCPY_SMALL` | One `W`-byte load and one `W`-byte store per trip at the same index, `W` in 1/2/4/8 |
| Equality compare | `AIR_MEMCMP_SMALL` | Two `W`-byte loads per trip, mismatch branch to a return of 0, success return of 1 |
| First-match search | `AIR_MEMCHR` | One byte load per trip at `src + i`, compare to a needle slot, found exit returns `src + i`, not-found exit returns 0; the count stays dynamic |
| String length | `AIR_STRLEN` | Byte load at `src + i` until NUL, exit returns the index; one byte at a time, never past the NUL |
| Difference reduction | `AIR_MEMCMP_SMALL` | Two loads per trip, XOR, OR into an accumulator; the accumulator's only later use is a zero test, which the 0/1 memcmp result preserves |

`AIR_MEMCPY_SMALL`, `AIR_MEMSET_SMALL` and `AIR_MEMCMP_SMALL` already existed
and every target lowers them. `AIR_MEMCHR` and `AIR_STRLEN` are new in this
lane: text, bytecode, the scalar interpreter, the bytecode VM and the
x86-64 lowering are implemented, and both opcodes also lower on AArch64 and
RV64 with page-safe word scans. `AIR_MEMCHR` is `a` = source address, `b` = needle word,
`c` = byte count, returning the first matching address or 0. `AIR_STRLEN` is
`a` = source address, returning the bytes before the first NUL. The pass adds
no runtime call. `AIR_MEMCMP_SMALL` returns 0 for equal spans and 1 for
different ones.

## Matched shapes

1. **Top-tested indexed loop** (three natural-loop members). One preheader
   `P`, header test `H`, body `B`, latch `L`; `H` branches into `B` or the
   exit; `B` jumps to `L` and `L` back to `H`.
2. **Bottom-tested indexed loop** (`do { ... } while (i < N)`). Two members:
   the body increments the counter and the latch's single `JNZ` tests it.
3. **Pointer-increment loop** (`while (n--) *d++ = *s++`). Two members: the
   body copies or fills through advancing pointer slots and the test
   decrements a count slot after testing it for nonzero.
4. **Early-exit compare loop**. Body branches on a mismatch to a return of
   0; empty forwarding bridges connect the fallthrough to the latch; the
   success exit returns 1.
5. **Early-exit search loop** (`for (i = 0; i < n; i++) if (src[i] == c)
   return src + i; return 0;`). Same bridge shape, but the header test is
   `i < n` with `n` a slot, the taken body arm goes to the found exit which
   returns exactly `src + i`, and the not-found exit returns 0. The count is
   consumed directly by `AIR_MEMCHR`, so it need not be a literal.
6. **cmemsearch search loop** (`__builtin_memchr`): the header exits on the
   taken arm when `i >= n`, an induction-copy slot carries the index into the
   body, the body records `src + i` in an address slot, and the found exit
   publishes it into the result slot the done block returns. The rewrite puts
   one `AIR_MEMCHR` into the result slot and retires the found exit.
7. **strlen loop** (`while (p[n]) n++; return n;`). The header loads one byte
   at `p + n`, branches while it is nonzero, and the body advances `n`. The
   exit returns `n`, so the rewrite to `AIR_STRLEN` leaves exactly the same
   final value.
8. **Reverse counted loop** (`for (i = N; i-- > 0;)`). The header tests the old
   counter for nonzero and decrements it, so the body visits `[0, N)` from
   high to low. The same range, trip count and width checks apply.
9. **Difference-reduction loop** (`diff |= a[i] ^ b[i]; return diff == 0;`).
   The accumulator is initialized to zero, ORs the XOR of the two loaded
   elements each trip, and is read afterwards only by an `eq`/`ne` zero test.
   The rewrite stores the 0/1 `AIR_MEMCMP_SMALL` result in the accumulator, so
   that same test keeps its truth value; a raw escaping accumulator is
   refused.
10. **Two-way unrolled loop** (`i += 2` with elements at `i` and `i + 1`). The
   body has one memory pair per element at offsets exactly {0, 1}, the latch
   advances by two, and the covered range is exactly `2 * ceil(N / 2)`
   elements: for odd `N` the last trip touches index `N`, just as the original
   source does. The copy direction proof is the ordinary forward one.

In every shape the loop has one entry preheader and no other outside edge
into a member. Bridge blocks must be empty one-successor forwards.

## Common proof facts

- The counter slot is initialized to literal zero in the preheader, changes
  by exactly one per iteration (or, for pointer loops, is tested for nonzero
  and decremented by one), and is dead on every exit. Single-slot liveness
  allows earlier unrelated reuse of the same AIR slot.
- A bound must be a compile-time constant: `imm`, `copy`, `sext`, `zext`
  and pure constant arithmetic (`add`, `sub`, `mul`, `shl`, `shr`, `and`,
  `or`, `xor`). A slot bound is accepted only when the slot's entry write is
  itself such a constant. Every byte count is 1..128.
- Every memory address is exactly `base + counter * W` (indexed shapes) or
  `base` advanced by `W` each trip (pointer shape), where `base` is a
  loop-invariant slot read or frame address and `W` is the access width.
  Base slots are never written in the loop.
- Volatile and floating accesses, atomics, calls, raw assembly, switches,
  traps, nested loops, multiple loop exits other than the compare's two
  returns, and any other address shape are refused.
- Every loop value is consumed by a checked chain, or is a dead pure value
  with no side effect. A dead load, call, division, atomic or slot write is
  refused even when its result is unused.

## Dynamic bounds

Bounds may be non-literal *syntax* when they fold to a literal through the
constant-expression evaluator (including a preheader slot holding such a
value). A genuinely runtime trip count is refused for the bulk copy/set/compare:
`AIR_MEMCPY_SMALL`, `AIR_MEMSET_SMALL` and `AIR_MEMCMP_SMALL` take their byte
count as an immediate, so a dominating clamp `n <= 128` bounds the loop but
does not give one exact size. For the same reason `while (n--)` is admitted
only when `n` holds a literal at loop entry. The search idiom is the
exception: `AIR_MEMCHR` takes the count as an operand, so its count slot may
be genuinely dynamic.

## Copy direction

`AIR_MEMCPY_SMALL` has overlap-safe (memmove) semantics on every target, but
a forward byte loop is *not* memmove when `dst > src` and the ranges overlap:
the loop re-reads bytes it has already overwritten. The pass therefore
requires a static direction proof, not just the intrinsic's contract:

- the two bases are the same value, or their slots are defined by one common
  value (equal addresses);
- both bases resolve to frame addresses (or frame address plus a literal)
  through a single dominating definition, and `dst <= src` (forward-safe) or
  the ranges are disjoint (`dst >= src + bytes`).
  For a reverse loop the condition is mirrored: `dst >= src` or
  `dst + bytes <= src`.

Two ordinary pointer arguments have no order or alias fact in AIR, so such a
copy is refused even when a caller would pass disjoint buffers. This remains
the main practical gap: AIR has no pointer provenance. Fill needs no
direction proof.

## Compare

The compare shape is admitted only when both loads have the same width and
stride, the final branch condition is true exactly on mismatch (a direct
`icmp ne` or a `ne`/`eq` with zero, with the polarity folded), the mismatch and
success exits are literal returns of 0 and 1 with no other predecessor than
the branch/header, and the counter is dead on both exits. Both spans are read
only, so overlap is harmless. One nuance is explicit: the loop may stop at the
first mismatch while `memcmp` reads the whole span. The rewrite is exact for
programs whose compared spans are readable for the full extent, which is the
usual contract of such a function; fault ordering of a partially invalid span
is not preserved.

## Rewrite

`air_loop_idiom_commit` re-runs the complete proof and compares every field
before editing. The body becomes the intrinsic (for compare, the success block
returns `memcmp(...) == 0`). The remaining members and the mismatch exit
become `nop` blocks; the preheader and body are retargeted with `next` when
the physical layout allows it, otherwise `jmp`. Trailing dead blocks are
truncated, so the loop's blocks and jumps disappear rather than staying as
unreachable code. The ordinary optimizer then removes the dead values and
recomputes liveness.

## AIRRules

The pass is driven by the same rule source as the other CFG adapters:

```
rule lower_memory_loop
  match cfg| memory_loop(head:block)
  require counted_memory_idiom(head) as idiom
  rewrite cfg| lower_memory_idiom(head, idiom)
end
```

`tools/gen_optimizer_rules.py` emits `air_rewrite_memory_idiom(f, head)` into
`rewrite_cfg_optin.h`. `air_rewrite_loop_idioms` scans natural-loop headers
and calls that adapter; the adapter re-proves the idiom immediately before
the C commit. The DSL expresses the rule shape; the CFG, address, trip-count,
liveness, direction and compare facts are C proofs because the DSL has no
loop-membership or alias predicates.

## Tests and evidence

- `tests/test_air_loop_idiom.c` (ctest `air_loop_idiom`) builds canonical AIR
  loops directly: 8 admitted rewrites (byte/word fill, byte/word frame copy,
  equal-base copy, three compare loops) and 25 rejected controls covering
  unproven overlap, zero and oversized trips, volatile, atomic, stride and
  load-width mismatches, memory outside the body, a second store, non-literal
  bounds, nonuniform wide fill, a store not fed by the load, a base written in
  the loop, a broken backedge, a nonzero counter init, a second body branch, a
  call in the loop, a branch on equality, wrong compare return literals and
  disagreeing load widths.
- `tests/c23/loop-idioms/check.py` (ctest `air_c23_loop_idioms`) compiles
  real C with host gcc, stock AIRcc (`--no-air-loop-idioms`) and the default
  (`--air-loop-idioms`). All three runtime outputs must agree, and per-function
  AIR assembly bytes are compared. Admitted functions must change; every
  control must be byte-identical. The gate currently admits 23 real loops
  (fill/copy/compare/do-while/pointer/reverse/unrolled/search/strlen and
  `__builtin_memchr`'s cmemsearch shape) and keeps 15 controls unchanged. `air_memchr` and `air_memchr_targets` execute the new
  opcodes in the interpreter, on native x64 and (for `memchr`) under qemu on
  AArch64 and RV64 for both opcodes. It also checks that the explicit flag equals
  the default, that the disable flag restores stock code, that `-O0` quietly
  disables the default, and that an explicit flag at `-O0` is refused.

Measured encoded bytes on x86-64 SysV (`-O2`, Release):

```
fill8                44 ->   31      local_copy          202 ->  208
fill17               44 ->   56      local_word_copy     198 ->  207
fill32               44 ->   58      eq8                  76 ->   71
fill64               44 ->   72      eq64                 76 ->  155
fill128              47 ->  100      eqw                  73 ->   83
dw_fill              37 ->   51      dw_local_copy       176 ->  152
ptr_fill             47 ->   50
```

Unchanged controls: `ptr_copy` (two argument bases, unproven direction),
`overlap`, `fill_dynamic`, `fill_volatile`, `fill_wide`, `fill129`,
`live_index`, `ne8` (inverted result convention), `eqv` (volatile compare).

The x86-64, AArch64 and RV64 MEMCHR and STRLEN lowerings are page-safe word scans: align
to 8, then test 8-byte words with the haszero/hasbyte masks while the word
stays inside one page and (for memchr) inside the remaining count, and fall
back to byte reads at a page edge or in the tail. On x86-64, search is 6.58x
and strlen 2.31x. The intrinsics are not always shorter: a 128-byte fill or a vectorized
64-byte compare grows the encoding while replacing many loop trips with a
handful of vector operations. The pass is a throughput idiom, not a size-only
peephole.

### Measured speedups

The runtime effect was measured on Linux x86-64 SysV against
`--no-air-loop-idioms`, one process per benchmark, functions pinned to one
core with 64-byte alignment. Each row is the minimum over five interleaved
rounds; the speedup is the median of paired per-round `off/on` ratios. The
A/A column is the same statistic between two identical default builds, so it
is the noise floor: differences below it are not claimed.

```
bench        on ns     off ns   speedup   A/A
fill8         1.70       6.79     3.95x   1.03x
fill16        1.37      12.29     9.00x   1.00x
fill32        1.62      23.47    14.99x   1.00x
fill64        1.57      41.94    26.23x   0.99x
fill128       1.96      83.08    40.26x   0.99x
copy8        13.97      20.57     1.46x   1.00x
copy16       22.99      44.29     1.93x   0.99x
copy32       44.51      86.41     1.94x   1.00x
copy64      114.93     142.16     1.24x   0.98x
copy128     226.92     310.58     1.38x   1.00x
cmp8          1.86       8.85     4.75x   1.01x
cmp16         1.95      16.17     8.17x   1.00x
cmp32         2.17      30.65    14.14x   0.99x
cmp64         2.62      56.73    21.65x   1.00x
cmp128        3.95     117.67    29.36x   1.01x
ctl_fill     62.18      63.74     1.00x   1.02x
sfind128     17.72     114.45     6.58x   1.00x
slen128      13.46      31.14     2.31x   1.00x
```

`ctl_fill` is a runtime-bound fill the pass never matches: its 1.02x confirms
the control procedure. Fill and compare are far outside the A/A error bar;
copy wins are smaller because the measured function also initializes the
source and sums the result, and call overhead dominates the 8-byte case.

## Remaining idioms and why they are not admitted

- **Popcount, count-trailing/leading zeros, byte swap**: AIR has no generic
  popcount/clz/ctz/bswap opcode. `x64_ctz`, `x64_tzcnt` and `x64_bsr32/64`
  are target-specific and do not define a portable idiom. (The separate C23
  source-native popcount pilot is a CIR rule, not this AIR pass.)
- **Min/max and sum reductions**: the existing `icmp`/`select`/`add` are
  already the minimal AIR form; no builtin or vector reduction exists at this
  level. The difference reduction above is admitted only because its result
  feeds a zero test that `memcmp` preserves.
- **Nested loops**: outside the canonical shapes; each needs its own
  trip-count and direction proof.
- **Copy between two unproven pointer bases**: no pointer provenance in AIR.
- **Genuinely dynamic trip counts**: the AIR memory intrinsics take an
  immediate byte count.
