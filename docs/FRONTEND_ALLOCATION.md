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

## Combined frontend qualification (2026-12-31)

The allocation and token representation changes were integrated with the
preprocessor's single directive classification, cached identifier lookup,
validated inert-argument borrowing, lexer identifier fast path, and the
parser's normalized attribute names and pointer-based attribute queries.
The inert-argument eligibility check uses `fe_token_hash`, not the raw
`hash` field: for an indirect expansion location the latter is an index,
not a spelling hash. Existing hide-set normalization and builtin checks
remain required.

Baseline: `1738b9f1739d277ae2dbbe33b9467bff033714f4`.
Combined compiler: `b24766b3ca50eb2334cdd103fcca11928598b9b8`.
GCC 16.2.1 release bootstrap, native AIR stage 3 for both arms, system
allocator, Ryzen 7 7745HX. Both candidate and baseline were built from
exact source pins; the CPython compilation comparison replays the same
232 original O3 translation units on the two native drivers, with an
identical baseline repeated as A/A. All object, exit, stdout and stderr
hashes agree across the three arms.

| Workload / metric | Candidate vs A | A/A vs A |
| --- | ---: | ---: |
| 9 mixed real TUs: preprocessing retired instructions | -9.84% | -0.01% |
| 9 mixed real TUs: syntax-only retired instructions | -13.75% | +0.00% |
| 9 mixed real TUs: native object retired instructions | -6.49% | +0.00% |
| 232 CPython O3 TUs: retired instructions | -11.77% | +0.004% |
| 232 CPython O3 TUs: CPU seconds (38.00 to 32.28) | -15.06% | -0.17% |
| 232 CPython O3 TUs: summed wall seconds | -15.28% | -0.09% |
| 232 CPython O3 TUs: geometric mean per-TU peak RSS | -21.58% | -0.11% |
| Maximum per-TU peak RSS (153.6 to 123.1 MiB) | -19.87% | +1.23% |

The nine-TU figures are medians of three A/A/B rotations; the complete
232-TU figures are one A/A/B rotation. Other host CPUs remained active,
including CPU6's sibling, so CPU, wall and cycles are preliminary rather
than controlled quiet-host timing. Retired counts, RSS and exact output
comparisons give the stronger evidence. These are compiler throughput
improvements, not a claim about generated-code runtime.

Correctness: strict native bootstrap 57 TUs in stages 1, 2 and 3, identical
stage digests and nine smoke checks; 11 upstream projects (61 audited
objects, including TinyCC's actual `make test`); 101 frontend unittests;
3,120 rescan expressions; 92 PP oracle comparisons; TinyCC PP 21/21;
132,600 identifier guard cases; token-layout and arena checks; 96 source
corner cases; AIRbrush roundtrip/provenance/execution checks; 295 complete
serialized token witnesses and byte-identical O3 objects for 57 AIR and
232 CPython TUs. No compiler/backend code was changed after the measured
pin; this section is documentation only.
