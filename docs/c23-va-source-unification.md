# C23 stdarg source unification (x64 SysV)

The previous header made `va_arg` a C helper expansion for native output
and a private semantic builtin for LLVM output. That duplicated the ABI
traversal in tokenized C and made native preprocessed source unsuitable for
the LLVM backend. The existing public `__builtin_va_arg` already reaches
CIR_VA_ARG with requested source type, including native x64 scalar,
aggregate, extended float and wide integer lowering.

Use the same standard builtins in both output modes:

* `va_start` (including C23 optional/zero named tail), `va_arg`, `va_copy`,
  `va_end`, and the GNU `__va_copy` spelling now lower to semantic CIR
  operations. The native SysV lowerer still owns the register save image,
  independent GP/SSE cursors, overflow alignment, mixed aggregate handling
  and native wide/extended-scalar representation. The typed AIR LLVM
  adapter lowers supported promoted scalars to the AIR semantic variadic
  operations. No target ABI is reconstructed by the parser or preprocessor.
* `__builtin_air_llvm_va_arg` remains a compatibility alias for prior
  preprocessed source, with the same AST/CIR operation as the public
  builtin. Its capability probe now reports x64 support, not an output
  selection. The new header never emits the private spelling.
* Remove the obsolete FeOptions.llvm_ir parser/preprocessor mode bit. The
  remaining IEEE FMA selection has genuine architecture/feature gates:
  the typed LLVM module does not carry native target FMA feature flags and
  therefore retains the ordinary libm call. The actual LLVM driver choice
  remains distinct from target capabilities.
* Old native preprocessed source that includes the old helper body remains
  ordinary C and works with native codegen. New -E source preserves typed
  builtin fetches rather than the helper, so the same .i can be compiled
  natively or by the typed AIR LLVM path. No user-defined mode macro changes
  this decision. The old helper symbol-name rejection is no longer needed.

The RISC header recipes remain deliberately unchanged semantically:
AArch64's record va_list and RV64's pointer va_list need a target-specific
lvalue/address parser and directly typed native traversal before replacing
them. The public direct va_arg builtin capability is false there; the
header still exposes va_arg through the existing native recipe. Other
unsupported targets do not acquire a C vararg ABI simply by including
the header. MS ABI variadic function definitions are still rejected, with
existing supported MS calls/entries and explicit SysV functions unchanged.
The private native helper call interception remains for RISC and older
preprocessed inputs.

The new LLVM scalar adapter still explicitly declines aggregate and
extended-scalar variadic ABI, old-style indirect calls, non-SysV conventions,
and unsupported alignments. Those paths had broader coverage in the legacy
direct exporter; retaining native oracle tests plus explicit adapter
rejections is not equivalent to full LLVM parity. Existing native direct
va_arg lowering rejects stack alignment above 16; the old header helper
only rounded to 16, so do not infer general over-aligned ABI support from
its ability to preprocess or compile some examples.

Next: introduce RISC semantic cursor operands and native lowering only with
AArch64/RV64 cross-TU runtime ABI gates; merge their header branches once
verified. Add actual aggregate/extended variadic ABI support in the typed
LLVM adapter independently; fixed-prototype indirect scalar calls now share
the same source-promoted ABI as direct scalar variadics.

Regression coverage: existing native full vararg/ABI matrix (including
wide, x87, odd/packed/mixed aggregate and overflow controls), old and new
preprocessed source, typed LLVM direct/indirect scalar variadic calls, scalar variadic
definitions and bitcode artifacts, explicit unsupported typed aggregate/
extended variadic and unprototyped indirect forms. RISC assembly equality is checked on available tools;
cross-execution remains a separate requirement.
