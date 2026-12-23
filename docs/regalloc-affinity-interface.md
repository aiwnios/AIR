# x64 whole-function allocation and typed affinities

The native SysV x86-64 experiment is opt-in with `--air-global-regalloc`.
`--no-air-global-regalloc` and the default retain ordinary allocation. No
fast-tier or optimization-level policy changes. Unsupported instructions,
Win64 entry, explicit pins/asm, varargs, nonlocal transfers, and over-budget
functions use the existing allocator. This is not a new ABI.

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
