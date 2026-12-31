# Explicit preprocessing-prefix headers

On a native Linux host, AIRcc can precompile one **forced include**. AIR's
private PCH stores the output of preprocessing and the header's macro-state
changes. It is not a Clang/GCC PCH, and does not store a parser AST. Parsing
the declarations and generating code still happen per translation unit.
Creation validates preprocessing, not C declaration semantics; syntax/type
errors in the declarations are diagnosed when consuming the prefix.

    aircc -O2 -std=gnu23 -Iinclude -x c-header ./include/common.h -o common.pch
    aircc -O2 -std=gnu23 -Iinclude -include-pch common.pch -c a.c -o a.o
    aircc -O2 -std=gnu23 -Iinclude -include-pch common.pch -c b.c -o b.o

The textual equivalent is **-include ./include/common.h** before each source
file, not an arbitrary include somewhere inside it. In particular, if a file
defines a configuration macro before its first ordinary include, *forcing*
the header earlier can change that file's semantics, with or without a PCH.
Use shared prefix groups known to support forced inclusion. There is no
implicit .gch lookup, build daemon or transparent persistent cache.

## Compatibility and failure behavior

* Run creation and consumption from the same directory with the same compiler
  installation, command-line -D/-U order, include search order, target and
  effective frontend options. Artifacts are local build products, not a
  distributable ABI: replacing the compiler or moving a header can invalidate
  one. Rebuild a rejected artifact or explicitly use the original -include.
* The versioned artifact carries typed output tokens including spelling, source
  and expansion locations, active macro definitions/undefinitions and counter
  state, guard and once information, original dependency ordering, source bytes,
  and positive **and negative** header search witnesses. The reader checks
  bounds and an integrity checksum, compares regular source files by identity
  and exact bytes, and re-resolves the include searches. It does not trust
  unchanged mtimes, or silently use an old prefix after a header is shadowed.
  Input and output budgets are bounded (128 MiB artifact limit). Treat PCHs
  like other compiler build artifacts: consume only trusted build inputs.
  They contain copies of the included source; do not distribute them as
  substitutes for binaries.
* Ordinary native C only; no extra -include with -include-pch. A mode-sensitive
  printable pragma requires building a matching -E PCH to use it with -E.
  Without such a pragma the same compatible artifact also works for textual
  preprocessing. -E -dM suppresses printable pragma tokens: for a prefix
  with mode-sensitive pragmas, build its dump-mode artifact with -E -dM
  -x c-header as well. A plain -E artifact is intentionally rejected in that
  case. -dM dumps the actual restored macro table. Use identical
  options when checking exact -E, -M/-MD, object and diagnostic parity.
  Depfiles retain the textual header dependencies. Add the PCH artifact
  itself as a prerequisite in the build system that explicitly selects it.
* Version 3 rejects prefix diagnostics, expansion of time-dependent builtins
  or __BASE_FILE__, external #embed resource/probes, and pragmas with state
  not captured in this format, such as pack, poison and push_macro. GCC target option
  push/pop/reset/target directives replay in macro order; ordinary #pragma
  once and include guards work. Such sources still
  compile normally through textual inclusion. Inactive branches and deferred
  macro replacement lists are not treated as executed directives.
* A failed creation never publishes partial output or overwrites the original
  header. A stale/incompatible explicit PCH is an error, not a silent fallback.

Clang's ASTReader checks language/preprocessor options and input files before
reusing serialized state. GCC's documented PCH similarly has a constrained
prefix position and configuration requirements. AIR borrows that validation
principle, not their format, AST or implementation. No FTLC dependency.
