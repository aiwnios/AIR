# C frontend allocation ownership

The C frontend uses stable chunked storage rather than moving objects whose
addresses are part of the parsed program. It separates the allocations by
lifetime; a single process-lifetime arena for everything would retain needless
scratch through code generation.

- Spelling arena: immutable, packed strings and identifier spellings.
- Preprocessor: aligned chunks hold macro definitions and their replacement
  tails, saved macro and pragma state, and header guard records. The chunks and
  PP state are released after preprocessing, except when the completed macro
  table is retained for `-dM`. Nested conditional directives use a small inline
  stack, growing only beyond its capacity.
- Parser context: chunked temporary lexical bindings, scopes, labels, jumps,
  VLA-region bookkeeping, switch range checks and diagnostics. Scope hash
  vectors are recycled by power-of-two capacity, so repeated short-lived
  scopes do not force repeated heap allocation or retain every prior vector.
  The context releases its chunks once parsing and diagnostics finish.
- AST: the existing typed stable slabs for Expr, Type, Stmt and Var remain
  separate. Auxiliary escaping records use a zeroed, aligned chunked arena
  (`fe_ast_alloc`); the normal chunks grow only to 128 KiB and larger requests
  get their own block without discarding the active chunk. AST identity and
  existing static slab cursors are retained for the frontend process lifetime.
  Do not reset this arena while any type, AST, or static frontend cache can
  still refer to it.
- Explicit heap owners: `fe_alloc` still returns individually owned zeroed
  heap storage for resizable arrays, temporary objects with `free` callers,
  and other non-arena owners. Audit lifetime before converting a call. CIR
  and backend scratch arrays keep their existing separate ownership; they
  must not be blindly migrated into an AST-lifetime arena.

Arena allocations are not individually freed or reallocated. In compiler
host ASan builds, newly allocated arena storage is poisoned and individual
allocations are unpoisoned with redzones; recycled parser index vectors are
poisoned while idle. This preserves intra-block diagnostic coverage rather than
hiding mistakes by placing all objects in one addressable allocation.

The frontend arena probe checks zero initialization, max alignment, pointer
stability across many chunk growths, and dedicated large blocks. Macro shape
tests exercise deep nested conditionals, many macro blocks, restore and dump.

## Compact preprocessing token locations

The shared C token record is 32 bytes on LP64, down from 40. Raw tokens and macro tokens whose expansion coordinates match their diagnostic location keep their inline cached spelling hash or pragma payload. Tokens with distinct expansion coordinates carry an index into a process-lifetime table of immutable (payload, line, column) records. A small exact cache shares repeated records; indices remain valid across table growth. The formatter and parser read metadata through accessors rather than assuming an inline range. No line/column truncation, including large #line values. This retains the existing frontend spelling lifetime; it does not change diagnostic paths, builtins, or macro expansion rules.
