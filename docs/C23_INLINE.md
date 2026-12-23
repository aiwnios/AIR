# Native AIRcc early C inlining

AIRcc lowers typed C bodies before emitting each CIR function. This is separate
from AIR's host-supplied tiered inlining hook and from the existing GNU
inline-only/asm immediate operand substitution.

* Try supported direct calls to same-TU static definitions marked
  `always_inline` at every optimization level, including `-O0`.
* At `-O2` and `-O3`, also try very small acyclic helpers, even
  without an inline keyword. `-fno-inline` and
  `-fno-inline-small-functions` suppress this heuristic, not forced
  inlining. `-finline-small-functions` permits the heuristic at other
  levels. Automatic small inlining is off in kernel mode.
* Count typed AST nodes as a cheap approximation of code size, and cap
  expansion per call, per caller, and by depth. This follows the motivation
  of GCC's early/small inlining, not its IR cost model or full IPA pipeline.
* Evaluate each argument once, before installing callee bindings. Initialized
  immutable, non-address-taken scalar values stay as CIR values; written
  and address-taken locals still get independent homes. Inlining without
  this distinction can add stack traffic and lose performance.
* Preserve prototype conversions, target feature checks, `noinline`,
  `noipa`, and ELF interposition. Recursion, variable-size storage,
  nested frames, unwinding-sensitive operations, opaque assembly and other
  unsupported bodies keep the native call. This is not a promise to inline
  arbitrary GNU functions, does not diagnose every unsupported
  `always_inline` construct as GCC might. Cross-file optimization is a
  separate opt-in mode; see [LLVM bitcode output](c23-llvm-bitcode.md).

GCC reference: [Options That Control Optimization](https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html)
(early inlining and small functions).

