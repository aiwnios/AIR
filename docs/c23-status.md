# AIR C compiler: validation status and remaining work

This is a Linux x86-64 snapshot, not a release or a claim of ISO C23/C2Y
conformance. The frozen, tested **code** commit (in the upstream AIR
repository; it is not in this monorepo's history) is
`b17b7837535a1517c47c38d104cd4570b3b0f007`. Documentation may be a
subsequent commit. See [the compiler guide](c23.md) for the normal development
workflow and [the measured performance note](c23-performance.md) for benchmarks.

## What is integrated

`aircc` drives the original C preprocessor and frontend, which lower the C AST
to typed CIR. The CIR-to-AIR adapter passes operations to the in-process AIR
backend. GNU as consumes the generated assembly; hosted object-only linking
uses GNU ld via the system GCC driver for CRT and libraries. The candidate
does not invoke GCC or Clang to compile target C and does not use LLVM IR.
The host compiler is used for the bootstrap seed, not for the stage-1/2/3
target C objects. The supported target in these results is SysV x86-64 LP64.

This snapshot includes C2Y declarations in `if`/`switch`, GNU attributes on
identifier labels, both underscored spellings of `typeof_unqual`, checks for
duplicate storage classes and address-taking of register compound literals,
and C2Y complex increment/decrement (only the real component changes). The
complex work includes single-evaluation sign and component builtins and
component-wise precision conversion for binary32, binary64 and x87 extended
formats, including signed zero and static initialization. It does not supply
binary128 arithmetic/ABI. See
[`tests/c23/native_smoke.py`](../tests/c23/native_smoke.py) for the permanent
language, ABI, and optimizer regressions.

GNU nested functions support **direct calls** using a private static chain
with an enclosing frame, including the tested variably modified result
case. This does **not** implement escaped function addresses, trampoline-based
closures, or an executable stack. Ordinary variably modified types and tested
VLA evaluation semantics are separate from the **unsupported GNU
variably sized record-member extension**.

Optimization policy in the public driver:

- `-O1`/`-O`: bounded shared virtual-slot SSA only for eligible small leaf
  functions (at most 12 blocks, 192 values and 24 virtual slots; no calls).
  No LICM at this level.
- `-O2`/`-O3`: guarded shared SSA and limited LICM. The shared passes do not
  promote arbitrary frame memory, do not promise a general alias model, and
  exclude applicable asm, volatile/atomic, variable-stack, returns-twice,
  `noipa`, debug/unwind and kernel cases. Each pass can be disabled
  independently using `--no-air-global-ssa` or `--no-air-licm`.
- `-O2`/`-O3` also enable scoped promotion of proven private C locals.
  This is separate from shared SSA. The pass preserves volatile accesses
  and excludes locals live across calls. Disable it with
  `--no-air-c-scoped-mem2reg`. Explicit `--air-c-mem2reg` selects the legacy
  pass unless scoped promotion is explicitly requested.
- `--air-c-sroa-copy-out` controls scalar replacement of a private
  16-byte local copied out once by ordinary struct assignment. It requires
  two fully initialized 64-bit integer or pointer fields, no address escape
  and no incoming aggregate copy. The stores remain at the assignment.
  At `-O3` the scoped planner can consume an existing scalar version for a
  proven single-store slice, including definitions outside entry. Mutable
  slices use ordinary scoped SSA; neither path widens cross-SSA admission.
  At `-O3` fully covered partitions of up to four disjoint 32/64-bit
  integer fields in plain 16–32-byte records can flow through up to eight whole-object copy-outs,
  incoming copies, and private-to-private copy chains. A shared bounded
  definite-initialization proof checks each observable copy and preserves
  copy order and external alignment; incomplete partitions stay in memory.
  The same O3 option can feed exact, initialized 8-byte subobject copies
  from a private 16–32-byte plain record through those slices. It preserves
  unaligned destinations and declines variable offsets, byte overlaps,
  unverified definitions, escapes, and non-ordinary memory accesses.
  This requires scoped promotion on native x86-64 SysV C at `-O2` or
  `-O3` without debug, asynchronous unwind, LTO or PGO.
  Enabled by default for eligible native `-O3` (not FAST); `-O2` remains
  opt-in. `--no-air-c-sroa-copy-out` disables it.
- `--air-c-sroa-snapshot` is an independent opt-in with the same target
  and scoped promotion requirements. It removes a private unsigned
  64-bit store staged for a single eight-byte copy at `-O2` and `-O3`.
  At `-O3` it can also keep a private 24-byte struct in three unsigned
  words between assignments, including a swap or updates to entire
  aligned unsigned words in nested members. It reads the original words
  before intervening assignments and skips words fully overwritten
  before copy-out. Escapes, calls in the sequence, partial-word stores,
  volatile or atomic members and unproven offsets retain storage.
  `--no-air-c-sroa-snapshot` restores the default.
- At `-O2`/`-O3` on native x86-64, small automatic `const` aggregates
  initialized at entry may have their byte reads folded before inlining.
  The fold uses target byte order and exact integral member layout, not
  source preprocessor flags. It leaves padding, unknown bytes, escapes,
  writes and volatile/atomic storage alone, and is disabled in debug and
  kernel modes. This handles ordinary object-representation tests without
  special-casing the names of the source functions that contain them.
- Native x86-64 C retains e-graph rewriting and full bidirectional
  scheduling at `-O2`/`-O3`. Select `--air-schedule=full` to skip
  only e-graph rewriting, without reducing the scheduling window or
  disabling bidirectional scheduling. Other levels retain the lighter
  `fast` default. The embedded AIR library and tier defaults are unchanged.
- These shared passes are not enabled by default at `-O0`, `-Og`, `-Os` or
  `-Oz`. `-funroll-loops` explicitly enables bounded exact-trip scalar
  specialization at `-O2`/`-O3`; `-fno-unroll-loops` cancels it. The small
  unroller shares the caller's budget with eligible structured inline
  bodies. It specializes 2–4 exact iterations and refuses unsupported control
  flow, frame observers, and memory semantics it cannot prove. It is **not**
  enabled by default and is not a general GCC unroll implementation.

## Exact validation

Stage 0 (host seed), then AIR stages 1–3 passed. The stage 2 and stage 3
objects, archive, driver and frontend match byte for byte. In-tree CTest
passed **121/121**; direct stage-3 smoke and preprocessing checks also passed.
Unchanged TinyCC at `79ba990875c3c316f8cd06672896063e38f40887` passed its
upstream split-source build and `make test` with stage 3 as the project C
compiler. Target invocations were audited, with zero forbidden or wrong
compiler invocations in the GCC runs below. The separately saved broad
inliner draft and unrelated optimizer experiments are not in this snapshot.

| Pinned gate | Selected inputs | PASS | FAIL | UNSUPPORTED | UNRESOLVED | SKIP |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GCC `standards-compile` | 367 files | 1,414 | 444 | 26 | 30 | — |
| GCC `standards-execute` | 75 files | 150 | 18 | 6 | 9 | — |
| GCC C2Y selection/complex focused execution | 7 files | 75 | 0 | 0 | 0 | — |
| Original Clang native C replay | 91,427 RUNs inventoried | 238 | 511 | — | — | 90,678 |

GCC rows count DejaGnu **assertions**, not programs. Of the 75-file execution
profile, **57 actual program executions passed and 3 failed**. The 7-source
C2Y run uses the original pinned `gcc.dg/dg.exp` and includes real runs of
`c2y-if-decls-{1,4,5,6,8,11}.c` and `c2y-complex-1.c`. It is separate
because the standard profiles' filename selection stops at C23-family cases.
Against `f6921c1`, the GCC compile profile replaced 24 named FAILs with
PASSes (including diagnostics in `c23-complex-{1,2,3,4}.c`,
`c23-if-decls-{1,2}.c`, and `c23-labels-3.c`), with none lost. The broad
GCC execution profile was unchanged. Clang's
`Parser/c2x-typeof-ext-warns.c` C2x RUN went FAIL→PASS with no lost PASSes.

The Clang audit inventories the unchanged `clang/test` tree but actually
replays **749** translatable original compile/preprocess RUNs with original
diagnostic/FileCheck controls. The other RUNs are **not successes**: many
require C++, other targets, an LLVM IR/AST artifact, Clang-only options,
or unmapped lit fixtures and tools. This is **not** `check-clang`.

### Linux, separate from this snapshot

A prior exact AIR stage-3 build from
`ad0ce44d454264bc912c0856ca664e2dcde8232c` built unchanged Linux v6.12
(`adc218676eef25575469234709c2d87185ca223a`), used original modpost and
linking, and booted its x86-64 PVH ELF in QEMU to userspace PID 1. A separate
probe also compiled that C PID 1 using the same stage 3 and observed
`AIR-C23-USPACE: compiled C PID1 alive`. The audit recorded 1,227 target
invocations, 54 host invocations, and zero wrong or forbidden target tools.
The kernel ELF SHA-256 is
`6355299f926a5476b4c6f8c23021bcd5a5d9e5c7afca5f1846db11239ed7a6ad`.
This was one pinned Linux configuration and boot path, not all configs or
legacy `bzImage` setup. **Linux was not rebuilt on the current code
checkpoint.** See [the PVH gate](../tests/c23/realbuild/README.md#self-built-compiler-and-64-bit-pvh-boot).

## What fails and what to investigate

### GCC

The 444 compile FAIL assertions in 92 source files split into **236 expected
error checks, 133 warning/note checks, and 75 excess-diagnostic checks**.
This is a breakdown of DejaGnu labels, not a root-cause count: an expected
error may be missing, early failure may hide it, or the diagnostic may
disagree in wording, position or severity. Inspect `gcc.log` before changing
semantics. The 30 compile UNRESOLVED assertions are GCC tree-dump expectations
in `c23-attr-{reproducible,unsequenced}-1.c`, not failed program runs. AIR
does not emit GCC's tree IR.

The broad execution profile's 18 FAIL assertions are nine excess-diagnostic
assertions for builds that did not produce an executable, six warning/note
assertions, and three actual runtime aborts. The *same nine* build failures
also generate nine UNRESOLVED records, so do not count them as further
miscompilations:

| Original `gcc.dg` source(s) | First observed blocker |
| --- | --- |
| `bitint-109.c`, `bitint-122.c` | GCC tree-pass controls `-fno-tree-ccp` and `-ftree-vrp`. Running without those flags is a separate control, not passing the originals. |
| `c23-imaginary-constants-5.c` | `1.if128` needs binary128 imaginary constants and a matching wider lowering/runtime. Do not map it to x87. |
| `c23-tag-5.c` | Unsupported `-fpermissive`; indiscriminately downgrading diagnostics is not equivalent. |
| `gnu23-empty-init-1.c`, `gnu23-tag-alias-{6,8}.c`, `gnu23-tag-composite-{3,4}.c` | GNU variably sized record members; ordinary VLAs are already implemented. This extension needs definition-time bound capture and record layout rules, not removal of the check. |

Priorities within the remaining original tests:

1. **Correctness:** isolate valid inputs rejected and strict constraints
   erroneously accepted before fixing warning phrasing. In `c23-complit-5.c`
   the register address fix makes two original assertions pass; earlier
   static initializer rejection still masks later checks. Test recovery
   without emitting code from an invalid TU. `gnu23-tag-2.c` also tests GNU
   `transaction_safe` in type compatibility; it is not an ISO constraint.
2. **True GNU runtime compatibility:** `gnu23-tag-alias-{2,5,7}.c` are the
   three observed aborts. GCC 16.2.1 passes all at its normal optimized
   settings; its `-fno-strict-aliasing` control also aborts on all three.
   These fixtures expect GCC to use type-based alias assumptions across
   different tagged aggregate types. They are not three established
   wrong-code bugs on defined portable C. Investigate sound type-based
   alias analysis separately, with real aliasing, character accesses,
   unions, and mixed-TU controls; do not hard-code results.
3. **Real-world build blockers:** the measured SQLite amalgamation
   encountered a missing GNU `__sync_synchronize` before producing an
   AIR object. Add actual compiler and hardware barrier semantics before
   claiming native SQLite build support; recheck for later blockers.
   Treat GCC-only option contracts, broad GNU varying record layout, and
   binary128 as separate features, not spelling aliases or no-ops.
4. **GNU type effects:** the GNU `__typeof__` function-pointer
   `noreturn` compatibility and codegen needed for
   `gnu23-typeof-1.c` is a separate link/codegen case, not solved by
   recognizing an attribute name or by hiding unresolved references.
   Ensure C23's plain `typeof` dialect behavior remains distinct.

### C23 label-position diagnostics

The native parser accepts labels before declarations and at the end of
compound statements in C23 and as extensions in earlier dialects.
`-Wfree-labels`, `-Wc11-c23-compat` and pre-C23 pedantic mode now
diagnose these positions. Pre-C23 `-pedantic-errors` and warning
promotion retain subsequent diagnostics instead of stopping at the first
label. A label on a real statement or another label, and a declaration
marked `__extension__`, are not misdiagnosed. This change does not
rewrite the AST or alter label or switch-target semantics.

The original, pinned GCC 15.2 compile fixtures
`c11-labels-{1,2,3}.c` and `c23-labels-{2,3}.c` went from 6 PASS
and 9 FAIL to 15 PASS and no FAIL. In particular AIR previously accepted
`c11-labels-3.c`
under `-pedantic-errors`; it now rejects it with all three messages.
Run the labels via the existing `custom-compile` profile and exact
`--case` basenames. The native frontend suite also checks warning
suppression, severity, attributes and execution of a valid C23 example.

### GNU attribute before an ellipsis

A GNU attribute list cannot annotate a variadic ellipsis. When a
balanced list immediately precedes `...` in a parameter list, AIRcc
reports the invalid token and consumes only the ellipsis for recovery.
The native parser keeps the existing prototype boundary and rejects
the translation unit instead of emitting the recovered type. GNU
attributes before actual parameters and unadorned C23 ellipses are
unchanged.

The pinned GCC 15.2 `gnu23-stdarg-1.c` now passes all four DejaGnu
assertions, formerly two. The combined six-file label/ellipsis group
passes 19/19. Native controls require the diagnostic at each malformed
declaration, nested prototype and definition, and check that a later
unrelated diagnostic is still reached. A separate valid control compiles
and executes an unnamed C23 variadic function and an attributed named
parameter through a function-pointer call at both `-O0` and `-O2`.

### Clang

Of 511 replayed FAILs, **467** are diagnostic checks, **29** preprocessing
checks, and **15** syntax-exit checks. These are again categories of checks,
not the number of semantic defects. Inspect each original control and AIR's
actual status independently. Examples at this pin:

- `AST/ByteCode/builtins.c` (second RUN): original C diagnostics are
  testable, but AIR first rejects missing `__builtin_memchr`. This points
  to a missing builtin and constant-evaluation behavior, not to a need for
  Clang's bytecode interpreter.
- `C/C2y/n3481.c`: AIR's incomplete-object-value rejection improved, but
  the full RUN still disagrees on void expressions and notes. Split genuine
  constraint/acceptance disagreement from recovery text.
- `Sema/gnu89.c`: the C89 identifier `restrict` is no longer rejected;
  the whole RUN still fails on the separate `main` diagnostic/note.
- `Parser/parser_overflow.c`: a known failing audited stress row was
  already present before this checkout. Track parser resource handling
  separately from diagnostic wording or parity.

Do not expand the Clang denominator by translating unsupported LLVM,
target, or lit-specific expectations into approximate passes. Diagnostic
wording fixes are worthwhile after matching acceptance, execution, and
diagnostic severity/location.

## Reproduce

Use separate clean checkouts for pinned GCC and LLVM sources. Pin the
compiler commit before measuring, and keep the bundled private headers from
that same snapshot. Run from the AIR repository root. These commands create
new output directories and do not require a Linux build.

```sh
set -eu
rev=b17b7837535a1517c47c38d104cd4570b3b0f007
work=$(mktemp -d)
python3 tests/c23/realbuild/self_host_gate.py \
  --repo "$PWD" --rev "$rev" --out "$work/bootstrap" -j4
src="$work/bootstrap/source"
cc="$work/bootstrap/stage3/aircc"
inc="$src/c23/frontend/include"

cmake -S "$src" -B "$work/build" -DAIR_BUILD_C23=ON -DAIR_BUILD_TESTS=ON
cmake --build "$work/build" -j4
ctest --test-dir "$work/build" --output-on-failure -j4
AIRC23_INCLUDE="$inc" python3 "$src/tests/c23/native_smoke.py" "$cc"
AIRC23_INCLUDE="$inc" python3 "$src/tests/c23/native_pp.py" --cc "$cc"

gccsrc=/path/to/gcc-source  # 5115c7e447fc07457443df874bf57840e8316d5f
llvmsrc=/path/to/llvm-project  # 392dfff97d29b59d77e5cac6d4b6ef2585fe7117
tccsrc=/path/to/tinycc  # 79ba990875c3c316f8cd06672896063e38f40887

# Exit 1 is normal for a profile with FAILs. Inspect all three reports.
for mode in standards-compile standards-execute; do
  python3 "$src/tests/c23/gcc_dejagnu.py" --gcc-source "$gccsrc" --cc "$cc" \
    --include-dir "$inc" --mode "$mode" --out "$work/$mode" || test -s "$work/$mode/report.json"
done
python3 "$src/tests/c23/clang/full.py" --source-dir "$llvmsrc" \
  --aircc "$cc" --air-include "$inc" --clang clang --filecheck FileCheck \
  --jobs 4 --json "$work/clang.json" || test -s "$work/clang.json"
python3 "$src/tests/c23/realbuild/clean_project_gate.py" tinycc \
  --repo "$tccsrc" --cc "$cc" --bootstrap-proof "$work/bootstrap/report.json" \
  --cc-arg=-fgnuc-version=5.1.0 --out "$work/tinycc" -j2
```

Use [the self-host gate](../tests/c23/realbuild/SELF_HOST.md) for artifact
hashes and provenance, [the GCC runner](../tests/c23/gcc-dejagnu.md) for GNU
DejaGnu 1.6.3, Expect 5.45.4, Tcl, strace and isolated execution
prerequisites, and [the Clang audit](../tests/c23/clang/FULL.md) for the
matching Clang/FileCheck 23.1.5 and sparse upstream checkout. On GCC, keep
`gcc.sum`, `gcc.log` and `report.json`; compare outcomes by assertion name
and multiplicity on a fixed selection. On Clang, compare file, original RUN
line, text, and status, and report SKIP boundary changes separately.


To reproduce the seven-source C2Y run, use this exact case list with the
pinned suite, the matching stage 3 and the normal isolated DejaGnu runner.
It adds only this selection in memory; the upstream source files, actions
and oracle do not change. All variables are from the shell block above.

```sh
python3 - "$src" "$gccsrc" "$cc" "$inc" "$work/c2y-focused-execute" <<'PYTHON'
from pathlib import Path
from runpy import run_path
import sys

src, gccsrc, cc, inc, out = sys.argv[1:]
runner = str(Path(src) / "tests/c23/gcc_dejagnu.py")
api = run_path(runner)
api["PROFILES"]["c2y-focused-execute"] = (
    "gcc.dg", "dg.exp", "run", False, ("c2y-",)
)
sys.argv = [runner, "--gcc-source", gccsrc, "--cc", cc,
            "--include-dir", inc, "--out", out, "--mode", "c2y-focused-execute"]
for case in ["c2y-complex-1.c", *(
    f"c2y-if-decls-{n}.c" for n in (1, 4, 5, 6, 8, 11)
)]:
    sys.argv.extend(["--case", case])
raise SystemExit(api["main"]())
PYTHON
```

### Cross-target status (`riscv64-linux-gnu` and `aarch64-linux-gnu`)

Beyond the default Linux x86-64 SysV snapshot above, `aircc` includes
cross-target lowering, ELF object/relocation emission, and a fail-closed
sysroot/linker contract for RV64GC Linux LP64D and AArch64 Linux LP64
(registered in CTest as `air_c23_cross_rv64` and `air_c23_cross_aarch64`):

- **RV64 Linux LP64D (`--target=riscv64-linux-gnu`) — verified end-to-end:**
  - Freestanding compilation (`-O0`/`-O1`/`-O2`), ELF64 `EM_RISCV` +
    `EF_RISCV_FLOAT_ABI_DOUBLE`, and relocations (`R_RISCV_CALL_PLT`,
    `R_RISCV_PCREL_HI20`, `R_RISCV_PCREL_LO12_I`) verified with
    `riscv64-linux-gnu-as` and `riscv64-linux-gnu-readelf`.
  - Bidirectional scalar integer/FP/pointer/indirect-call/outbound-variadic
    ABI (including RV64 `uint32_t` `sext.w` sign-extension, >8 int and >8 FP
    overflow, `float` NaN-boxing, callbacks, and bit intrinsics) verified
    against both `riscv64-linux-gnu-gcc` and `clang --target=riscv64-linux-gnu`
    under `qemu-riscv64`.
  - Separate `.o` objects, `.a` archives (`riscv64-linux-gnu-ar`), standalone
    freestanding `-nostdlib -static` executables, and **hosted glibc
    executables** (both dynamic via `qemu-riscv64 -L /usr/riscv64-linux-gnu`
    and `-static` via `qemu-riscv64`, using `<stdio.h>`, `<stdlib.h>`,
    `<string.h>`, `<math.h>`, `malloc`/`free`, `qsort` callback, `snprintf`,
    and `-lm`) verified end-to-end.
- **AArch64 Linux LP64 (`--target=aarch64-linux-gnu`) — freestanding & contract verified; hosted glibc blocked on hosts without an AArch64 sysroot:**
  - Freestanding compilation (`-O0`/`-O1`/`-O2`), ELF64 `EM_AARCH64` +
    `R_AARCH64_CALL26` / `R_AARCH64_ADR_PREL_LO21`, bidirectional scalar ABI
    against `clang --target=aarch64-linux-gnu`, separate `.o`/`.a` archives,
    and standalone `-nostdlib -static` executables verified via `clang` +
    `ld.lld` + `qemu-aarch64`.
  - Hosted `--sysroot=` header/CRT/linker fail-closed checks and `-###`
    forwarding are verified; full hosted AArch64 glibc execution and
    `aarch64-linux-gnu-gcc` ABI comparison require an installed AArch64 cross
    GCC/glibc sysroot (not present on this host).

### Known callback targets in private C functions

When small-function inlining is enabled, AIRcc can emit a direct call through
a function-pointer parameter if every visible caller passes the same internal
definition, directly or through other proven parameters. This changes neither
the function signature nor linkage, and creates no function clones. Unknown or
multiple incoming targets, an escaped owner or parameter, opaque assembly,
unsupported ABIs, and exhausted analysis limits keep the indirect call.
A discovered target is subject to the ordinary tiny-body inline budget, not
forced expansion of a large function solely because its definition carries
`always_inline`. See `tests/c23/native_callbacks.py` for direct, forwarded,
escaped, overwritten, volatile, recursive, aliased and foreign-ABI examples.
