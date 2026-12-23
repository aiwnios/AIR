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
  outside the defining value's full enclosing lifetime. Eviction changes
  the losing piece's pre-emission assignment, not a register at runtime.
* For at most 64 blocks and 64 AirVars, `x64_share_var_holes` solves live-in
  and live-out over all explicit successors, including backedges. Each
  executable VSET interferes with all other slots live at that point, even
  when its own output is dead. An already-spilled slot may share another
  slot's existing saved GPR only if it interferes with none of its owners.
  No additional callee saves are required. This solver gives the slot the same home on every
  edge; a separate transfer planner handles the narrow exception below.
* A typed VGET-to-VSET assignment gives a weak copy affinity. For small
  functions the existing `air_cfg_query_phi_operands` provides distinct
  predecessor definitions and their actual types. Up to four such queries
  supply a stronger tie-break for typed incoming slot copies. Preferences
  never override interference, preservation, class, or width checks. Typed
  same-block COPY can also reuse a dying operand at the actual copy point.
* Stable VGETs may read a saved register directly only without an intervening
  write to **that physical register**, including other variables sharing
  it. An adjacent safe integer computation feeding VSET can produce directly
  into the slot home if doing so cannot destroy an operand.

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
