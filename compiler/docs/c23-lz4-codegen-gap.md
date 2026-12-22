# LZ4 codegen gap: AIRcc vs GCC/Clang

Target: `lz4`, the worst runtime ratio in the benchmark matrix. Numbers are
from the pinned kit workload (4 MiB mixed data, compress + decompress), same
source, `-O2 -std=gnu11 -D_GNU_SOURCE`, one process at a time.

## Instruction counts (perf stat -e instructions, load-independent)

| Compiler | instructions | CPU time for 10 loops |
| --- | ---: | ---: |
| AIRcc | 14.04 G | 1.35 s |
| GCC 16.2.1 | 2.75 G | 0.42 s |
| Clang 23.1.5 | 2.64 G | 0.40 s |

AIRcc executes **5.1x** the instructions of GCC (5.3x Clang) but has a higher
IPC (about 10.4 vs 6.5 G instructions/s here), so the gap is generated-code
volume, not stalls.

## Where it goes

`perf` on the AIRcc build: `LZ4_compress_generic_validated` 53.4%,
`LZ4_decompress_generic` 8.3%, then `LZ4_putIndexOnHash` 6.8%,
`LZ4_hash5` 6.4%, `LZ4_count` 5.2%, `LZ4_hashPosition` 1.5%,
`LZ4_NbCommonBytes` 1.1%, `LZ4_writeLE16` 1.0%, `LZ4_getIndexOnHash` 0.9% -
about 20% in small helpers that GCC/Clang inline.

- The hot AIRcc function is 1,604 instructions with **670 stack-relative
  memory operands (42%)**: heavy spill code in one large function.
- GCC has no such symbol in the final binary - it inlines the whole
  compression pipeline and keeps the hot loop in registers.
- Remaining helper calls in the AIRcc binary (before -> after an experiment
  described below): `LZ4_hash5` 10 -> 12, `LZ4_putIndexOnHash` 6 -> 6,
  `LZ4_count` 3 -> 3, `LZ4_writeLE16` 2 -> 2, `LZ4_NbCommonBytes` 1 -> 1,
  `LZ4_hashPosition` 2 -> 0, `LZ4_getIndexOnHash` 2 -> 0.

## Experiment tried and reverted

`LZ4_FORCE_INLINE` is `static inline __attribute__((always_inline))`, but the
C23 caller budget (`c->inline_budget`, 512 AST-node cost per function) can
still drop such calls. Bypassing the budget for `always_inline` functions is a
source-level correctness fix, so it was built and measured with A/A controls
(9 alternating pairs): median ratio 1.008 (no win, one 1.39 host outlier),
and `LZ4_putIndexOnHash` was still called six times. It was reverted; no code
change from this investigation is landed.

`-O3` narrows the gap by only ~3% (1.683 s -> 1.629 s for 10 loops, against
GCC's 0.332 s).

## Precise gap

Three independent causes, none of them a one-line fix:

1. **Inlining**: `always_inline` helpers are not consistently expanded, and
   the inliner's cost model does not reproduce GCC's whole-pipeline inlining.
2. **Register allocation**: 42% of the instructions in the hot function are
   spill/reload traffic. Reducing it needs better live-range splitting,
   rematerialization and coalescing in the AIR register allocator.
3. **Loop codegen**: the AIRcc loop is not unrolled or strength-reduced the
   way GCC's/Clang's is, so each source operation becomes more instructions.

This is a backend code-generation project, not a targeted fix, so the gap is
documented rather than half-fixed.

## Register-pressure floor

Instrumented the x64 allocator (`x64_allocate_mode`) to report, per function,
spilled vs allocated values, their average live-range length, spill slots and
peak concurrent live values. For the LZ4 hot function (`nv=1663`):

| Metric | Value |
| --- | ---: |
| values with a register | 834 |
| spilled values | 683 (41%) |
| average live range, spilled | 3.8 instructions |
| average live range, allocated | 3.2 instructions |
| spill slots used | 5 |
| peak concurrent live values | 12 |

The spills are **not** long live ranges: spilled values live on average 3.8
instructions, and the five spill slots are reused constantly. The pressure
comes from the register pool: the X64 SysV scheduling target keeps
callee-saved GPRs for cross-block `AirVar`s and reserves three scratch GPRs,
leaving only **five** volatile GPRs for block-local SSA temporaries
(`t.gpr_limit = 5` in `air_sched_target_default`). A 1,663-value function
therefore spills 683 short-lived temporaries around calls, fixed-register
clobbers and local peaks.

Fix tried: lower the scheduler's GPR budget from 5 to 4 so the list scheduler
avoids pressure peaks. Instructions fell 14.365 G -> 14.304 G (-0.43%), but
the A/A runtime median ratio over 9 alternating pairs was **1.01** (no win),
so it was reverted. (The sched.c budget is not a precise model of the
allocator's pool, and the host noise is large.)

Floor: reducing these spills needs live-range splitting around pressure peaks
or folding a single-use spill into the consumer's x86 memory operand instead
of reloading it into a scratch register. Both are register-allocator projects;
no half fix was landed.

## Memory-operand fold (implemented, no opportunity, reverted)

Implemented the bounded allocator fix: when an ALU source operand is spilled,
emit `op dst, [rbp+disp]` directly (`x64_alu_mem`, sharing the reg,r/m
opcode) instead of reloading it into a scratch register and emitting the
register form. Built and measured on the LZ4 workload:

- instructions: 14,365,429,773 -> 14,365,428,584 (no meaningful change)
- the hot function contains **zero** `op reg,[rbp-disp]` ALU instructions with or
  without the change

So the condition never fires in this function: the spilled values feed
loads/stores/calls and address formation, not ALU source operands. There is
nothing to win here, so the change was reverted. The remaining spill cost is
in the store/reload traffic around those other consumers, which is the
live-range-splitting problem, not operand folding.
