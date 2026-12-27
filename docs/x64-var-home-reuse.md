# Reusing persistent integer variable homes on native x86-64

An AIR SSA value lives in a single block. An AirVar can keep a value across
a branch, call or backedge. The native allocator assigns hot integer AirVars
to callee-saved GPRs. It can reuse those registers for other AirVars when
whole-function liveness proves their contents never conflict.

At `-O2` and above, the SysV C frontend requests reuse for multi-block
functions with shared SSA, more than ten AirVars, at least one floating-point
or vector AirVar and no assembler. Use `--no-air-var-home-reuse` to disable
that request. The explicit `--air-var-home-reuse` option also covers other
eligible functions, including verified label dispatch. Integer home sharing
keeps the saved-register set and the temporary allocator's register pool
unchanged. Graph coloring and `--air-call-affinity` remain separate decisions.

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
  and frame/callee preservation are unchanged. Pins, raw assembler, nonlocal
  returns, variadic functions and custom register ABIs preclude reuse.
* Rank destinations by emitted read/write sites, using actual block counts
  when supplied, including measured zero. Without a profile these are
  static sites, not an estimate of loop trip counts. Bound graph/table sizes,
  word work per fixed point and iteration count; on resource limits or
  allocation failure keep the original mapping without partial changes.

The SysV shared SSA path also uses this liveness calculation for a separate
pool of floating-point and vector homes. In functions containing calls, the
backward walk records every AirVar live across any call and excludes those
variables from the caller-saved XMM pool. A captured value that outlives
its home still needs its own register or full-width spill. Call-free
functions with more than ten floating-point or vector AirVars can also
share this pool. The allocator reserves only the colored registers from
XMM8 through XMM13, leaving the low registers for arguments and temporary
values. Indirect jumps and assembler disable this path.

Inspect `-S -fverbose-asm` for `additional`, `indirect-sources` and
`candidate-targets`; verify the whole program's output as well. Focused
tests: `air_x64_graph_alloc` (closed/unknown JMPI, additional LADDR, switch
default and physical conflicts) and `air_c23_var_home_reuse` (phases spanning
backedges, calls and dispatch, eight GCC-checked executions).
