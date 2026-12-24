# x64 whole-function allocation and typed affinities

The native SysV x86-64 whole-function allocator is selected at `-O3`
(including AOT heavy mode); `--no-air-global-regalloc` opts out and
`--air-global-regalloc` forces it at any level. `-O2` and below keep
ordinary per-block allocation. The JIT tier API has no separate policy: the
embedder controls the same `AirFunction.x64_opt_flags` bit for each compiled
tier, so Tier 0/1 stay per-block unless the host sets it while Tier 2/3 can
enable it through the same bit. Unsupported instructions, Win64 entry,
explicit pins/asm, varargs, nonlocal transfers, and over-budget functions
use the existing allocator. This is not a new ABI.

## What crosses edges

In valid AIR, a value ID is defined and consumed within a block. An ordinary
COPY's input is `a` and its result is the current instruction ID, not `b`.
A block result is a branch condition or return operand, not a phi input.
Cross-block values are AirVars: predecessors write VSETs and a join reads
with VGET. The allocator never rewrites those values or the CFG.

* The main sweep uses the **post-fusion** last-use table and models GPRs
  and XMMs as separate physical files. It splits scalar temps across calls,
  respects incoming argument capture, protects fixed shift/divide registers,
  and emits transition saves/reloads. A split is never scheduled on an
  implicit or unrepresentable edge. The final spill word can be shared only
  outside the defining value's full enclosing lifetime.
* Under pressure, the scan looks up to eight instructions ahead to avoid
  evicting an operand that is about to be read. Among otherwise comparable
  choices it prefers the one with the latest end. If the victim served a
  direct use in the preceding 32 instructions, it keeps its register up
  to the eviction and spills only the suffix. The existing transition
  planner saves before the register is reused, unless a previous split
  already backed the value. The bounded searches only estimate cost.
  The post-fusion lifetime still covers every use, including implicit
  operands. Exhausting the unit budget retains the whole-piece spill.
* For at most 64 blocks and 64 AirVars, `x64_share_var_holes` solves live-in
  and live-out over all explicit successors, including backedges. Each
  executable VSET interferes with all other slots live at that point, even
  when its own output is dead. An already-spilled slot may share another
  slot's existing saved GPR only if it interferes with none of its owners.
  No additional callee saves are required. This solver gives the slot the same home on every
  edge; a separate transfer planner handles the narrow exception below.
* After the scan, the small slot solver can promote an integer slot
  updated in a natural loop with at least two static loop reads.
  Profile counts rank the candidates when available. Otherwise, each
  enclosing loop doubles the weight up to a factor of eight. Each slot
  gets a caller-saved register left idle in every block that reads,
  defines or carries the slot live. A call in any such block rules out
  promotion. Incoming arguments, fixed registers and scratch registers
  are excluded. Mixed regions keep their original homes.
* A typed VGET-to-VSET assignment gives a weak copy affinity. For small
  functions the existing `air_cfg_query_phi_operands` provides distinct
  predecessor definitions and their actual types. Up to four such queries
  supply a stronger tie-break for typed incoming slot copies. Preferences
  never override interference, preservation, class, or width checks. Typed
  same-block COPY can also reuse a dying operand at the actual copy point.
* Beyond 64 blocks or 64 variables, global allocation uses the bounded
  AOT interference solver in `x64_var_homes.h` before assigning stack
  slots. It handles up to 2,048 variables and 8,192 blocks subject to
  work limits. The resulting homes also apply to classic fallback blocks.
* Before the sweep, a reverse scan finds the next write to each physical
  register, tracking integer and XMM registers separately. A VGET or
  promoted frame read whose last machine use precedes that write can read
  the reserved register directly. These reads consume no temporary register
  or split unit. A snapshot needed after a write through any sharing slot
  still receives a separate allocation. Adjacent integer producers can write
  their VSET destination directly, including two-address updates.
* For integer arguments that die at a parallel SysV call, the global sweep
  prefers a free outgoing argument register after checking operand reuse,
  entry captures and fixed-register constraints. Classic and graph allocation
  retain the separate `--air-call-affinity` switch.
* The transfer planner may bypass one 64-bit integer slot at an acyclic
  two-predecessor join. Both arms must have an unconditional edge ending in
  their final VSET, and the slot's only read must be the join's first value.
  Both arms supply their local result to the register already allocated to
  the join read. No new register or stack home is introduced. Other shapes,
  including loop-carried transfers and multiple simultaneous copies, retain
  their stable slot homes.

The experiment does not implement a general parallel-copy shuffler or
critical-edge splitting, coalesce across unknown calls, or change GVN/PRE. Its bounded
slot solver can decline while the temporary allocator still runs; lack
of an affinity or a budget rejection is not permission to guess.

## Bounded regions and local value numbering

A larger SysV function can use segmented allocation in selected blocks while
the original allocator handles the rest. The two paths share the existing
AirVar/frame homes; raw AIR values never cross an edge. Regions never plan
cross-edge transfers or recolor AirVars. A zero-byte leading ELF label is a
legal block entry, not a physical clobber. Interior labels, indirect exits and
unsupported instructions remain classic; opaque asm/pin/setjmp constraints
still disable the segmented path. Constant-size memcpy uses the emitter's
reserved data/address scratch registers; its overlap handling is unchanged.

The regional scan considers up to 131,072 values and 65,536 blocks, with a
65,536-selected-value budget and a 100,000 split-unit ceiling. It accepts
complete 4–256-value blocks; it never cuts a live interval at a budget limit.
Named variables retain stable homes even beyond 64 slots. The independent
64-slot interference solver does not run on these mixed-region functions.
No block-by-value or variable-by-block allocation is introduced. Barrier
tables are sized by actual events, and the temporary array used to reverse
one value's pieces is sized by the longest split chain.

The earlier matched six-TU ablation varied only AEGraph local pure-node
hash reuse and the C adapter's dominator GVN. GVN changed zero objects
with local reuse either on or off. Local reuse itself changed two objects;
it reduced `longest_match` from 1,046 to 1,035 bytes. The dominator pass runs
first and needs a typed cross-block carrier; the later local scheduler cannot
have removed its opportunities in this experiment.

## Validation and measured effect

The global path was validated by forcing it on for every SysV function the
bounded scan accepts and comparing against the classic allocator's results:

* The full compiler test suite (Debug build, every `assert` active) passes
  except two tests that assert classic-allocation *policy* shapes rather than
  behavior: `air_local`'s call-clobber boundary expects a whole-range spill,
  while the global sweep splits at the call (save, then reload into another
  register), and `air_x64_call_home` expects gap-independent bytes in the
  default mode. With those two policy checks relaxed, both tests' remaining
  assertions and their native executions pass, including under ASan+UBSan.
* Every C23 native compile-and-run test passes with the global path forced,
  as do the random-function backend fuzz tests.
* The aircc benchmark corpus (lz4, xxhash, zlib, kissfft, qoi, stb, minimp3,
  cjson, lua, sqlite scan/index) builds with `--air-global-regalloc` and
  produces exactly the GCC reference output; zlib's `minigzip` bytes are
  identical across the classic, global and GCC builds.

Static effect at `-O2` (instructions / frame references per function):

| unit | classic | global |
| --- | --- | --- |
| zlib `crc32_z` | 598 / 120 | 595 / 108 |
| zlib `deflate_slow` | 628 / 61 | 612 / 61 |
| lua `luaV_execute` | 8757 / 3462 | 8767 / 3454 |
| lua whole object | 78813 / 14005 | 79182 / 13383 |
| sqlite `sqlite3.o` | 280578 / 53880 | 281321 / 53030 |

Frame references fall by 1.6–10%, while instruction counts are within ±0.5%
except `deflate_slow` (-2.5%). An interleaved same-compiler runtime A/B
(median child CPU time, nine samples) puts every workload within the
observed A/A noise band: lz4 1.04x, xxhash 1.00x, zlib 1.00x, kissfft 0.99x,
qoi 1.05x, stb 0.99x, minimp3 0.97x, cjson 1.00x, lua 0.95x, sqlite-scan
1.01x, sqlite-index 1.02x (ratios below 1 are faster with the global path).

**Decision: enable the global path at `-O3`; keep it opt-in at `-O2`.**
The O2 code-quality change is small and mixed and the runtime difference is
not distinguishable from noise, so O2 keeps the classic allocator. O3 is the
aggressive AOT tier and now uses the global path by default; an explicit
`--no-air-global-regalloc` restores the classic allocator there. Revisit when
a workload shows a reproducible runtime gain at O2 or the instruction-count
regressions on large switch-heavy functions are understood.

## Follow-up comparison at -O3

The baseline here is the original working-tree global allocator on top of
`928f93b4`, including its uncommitted changes. A checkout of the commit
alone lacks that allocator. Both compilers used Debug CMake builds and
compiled the same ten projects with `-O3` in place of `-O2` in the
`aircc-bench-20261219/run.py` recipes. The kit lives alongside AIR in this
workspace. All eleven workloads agreed with the kit's GCC reference under
its output checks, including the floating-point tolerance for kissfft.

The totals below count each linked executable once. SQLite contributes
about two thirds of the instructions. Counts from GNU objdump include
alignment instructions. References through RBP include local variables
as well as spills. The last row uses the text column from GNU size.

| Static measure | Original global | Updated global | Change |
| --- | ---: | ---: | ---: |
| Instructions | 423,238 | 412,294 | −2.6% |
| RBP-relative references | 76,786 | 73,746 | −4.0% |
| Register-to-register mov instructions | 60,230 | 52,352 | −13.1% |
| Text bytes | 1,844,729 | 1,797,950 | −2.5% |

Seven interleaved runs per binary on CPU 12 gave the following median
times for the timed region of each workload. The geometric mean time
ratio was 0.999, so the aggregate runtime was effectively unchanged.

| Workload | Original ms | Updated ms |
| --- | ---: | ---: |
| LZ4 | 235.1 | 241.1 |
| xxHash | 274.3 | 272.7 |
| zlib | 337.8 | 329.0 |
| kissfft | 321.5 | 323.3 |
| QOI | 237.6 | 234.3 |
| stb | 368.1 | 363.8 |
| minimp3 | 372.4 | 362.7 |
| cJSON | 227.1 | 226.0 |
| Lua | 659.9 | 659.9 |
| SQLite scan | 182.3 | 194.5 |
| SQLite index | 346.9 | 339.2 |

Longer follow-up runs confirmed two regressions. Across five interleaved
samples, SQLite with 35 scans took 4.8% longer and LZ4 with eight iterations
took 2.4% longer. The static savings alone do not justify enabling global
allocation at lower optimization levels.

## Loop promotion and pressure splitting

This comparison uses the updated global allocator from the preceding
section as its baseline. Both builds used the same compiler options and
kit. The pressure test in `tests/test_x64_global_alloc.c` holds 16 integer
values live and checks the emitted native function on 512 inputs per
variant. The original fixture shrank from 204 to 184 bytes. The variant
with a repeatedly read value needed again after eviction shrank from 176
to 164 bytes. It also checks the actual segment boundary, save register
and stack word. A separate CFG test checks that a temporary or a call in
a block carrying the slot around a backedge prevents unsafe reuse.

Across the ten linked executables the change removed 86 RBP-relative
references, 53 instructions and 320 text bytes. It added 27 register
moves. This is a small aggregate change. The largest relative reduction
in frame traffic was in kissfft, from 277 to 257 references.

A broader experiment promoting loop-invariant inputs and single-read slots
slowed xxHash. Restricting promotion to repeated reads of updated slots
left the xxHash and LZ4 executables byte-identical to this baseline. In a
longer interleaved comparison with five samples per variant, kissfft
(2,800 iterations) went from 664.7 to 633.9 ms, SQLite scan (21 iterations)
from 595.0 to 581.8 ms and SQLite index (1,600 iterations) from 691.1 to
675.6 ms. These are medians on one machine.

With the kit's standard iteration counts, five interleaved samples per
variant gave a geometric mean time ratio of 0.994 across all eleven
workloads. All outputs matched the GCC reference. Kissfft improved by
3.8%, Lua by 2.0% and SQLite index by 2.1%. SQLite scan took 1.6% longer
and zlib took 1.5% longer. The change in direction on SQLite scan and
timing variation of up to 1.3% on identical binaries make small differences
inconclusive.
