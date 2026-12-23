# Reusing persistent integer variable homes on native x86-64

AIR SSA values are block-local. An AirVar is different: VSET writes a home
that later VGETs may read after a branch, call or backedge. The stock
allocator gives hot integer homes a callee-saved GPR for the entire
function. With `--air-var-home-reuse`, additional AirVars can use those
same GPRs when whole-CFG liveness proves that their contents never conflict.
This switch is off by default. It neither changes the saved-register set
nor takes a register away from the temporary allocator; -O3 graph coloring
and `--air-call-affinity` remain separate decisions.

* Solve `IN[b] = upward_reads[b] ∪ (OUT[b] − writes[b])` to an actual fixed
  point. OUT joins the taken and fallthrough blocks for JNZ, the default
  and every case range for SWITCH, the direct successor for JMP/NEXT, and
  nothing for RET/TRAP. JMPI joins all possible source-language target
  blocks. No use of adjacency estimates or guessed dynamic edge counts.
* A C address-taken label lowers through a block-leading CIR_LABEL_MARK.
  The C frontend marks these compiler-created, zero-byte native ELF label
  records, using an otherwise unused immediate. All markers must pass the
  ordinary strict label verifier. The target set includes every such
  published label and every explicit AIR_LADDR. One untagged marker, a
  missing target set, or an unannotated generic producer means **all AIR
  blocks**, including block zero. Actual machine assembly and markers
  that are not block entries retain the baseline allocation.
* Walk each block backwards from OUT. A VSET conflicts even when it stores a
  dead result: the write would destroy an overlapping live home. VGET covers
  simultaneous reads, including live-in values with no local definition.
  The separate temporary allocator checks writes to physical registers (not
  just variable IDs) before reusing a captured read. Original global owners
  and frame/callee preservation are unchanged. Only integer homes use the
  extra capacity; never XMMs, pins, raw assembler, nonlocal returns, leaf
  shortcut palettes, variadic functions or custom register ABIs.
* Rank destinations by emitted read/write sites, using actual block counts
  when supplied, including measured zero. Without a profile these are
  static sites, not an estimate of loop trip counts. Bound graph/table sizes,
  word work per fixed point and iteration count; on resource limits or
  allocation failure keep the original mapping without partial changes.

Inspect `-S -fverbose-asm` for `additional`, `indirect-sources` and
`candidate-targets`; verify the whole program's output as well. Focused
tests: `air_x64_graph_alloc` (closed/unknown JMPI, additional LADDR, switch
default and physical conflicts) and `air_c23_var_home_reuse` (phases spanning
backedges, calls and dispatch, eight GCC-checked executions).
