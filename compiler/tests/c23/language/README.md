# C23 language and execution probes

50 independent translation units, no generated expectations. The 7 acceptance-only and 14 rejection inputs exercise preprocessing, declarations and diagnostics. The 29 programs under `run/` must both pass syntax checking and produce a native executable that exits 0. Together these yield 79 checks. These are focused probes, not a C23 certification suite.

From the repo root, for example:

    python3 tests/c23/language/check.py --cc ./path/to/aircc --json /tmp/aircc-language.json
    python3 tests/c23/language/check.py --cc gcc --phase syntax
    python3 tests/c23/language/check.py --cc clang --phase run --cflag=-O2
    python3 tests/c23/language/check.py --cc ./path/to/aircc --name bitint --name embed

`--cc` is required. There is no host-compiler fallback or interpreter. `--phase syntax` uses `-fsyntax-only` (it does **not** exercise AIR); `--phase run` compiles, links and executes each program in a temporary directory. To measure AIR, explicitly pass the AIR driver; `--cc clang` and `--cc gcc` are host reference runs. Add `--cflag=-v` and inspect the JSON diagnostics for pipeline investigation. The JSON file contains each invocation, stage, diagnostic/output and exit status; pass and fail are never inferred from stdout text alone. Programs returning nonzero or faulting fail. Rejections need an ordinary nonzero exit, an input-specific error diagnostic, and a passing baseline syntax check. An unavailable compiler exits 2, not success. A failure is left visible even if a known limitation causes it.

Coverage includes `_BitInt` wrap/sign, wide shifts, `nullptr`, `typeof_unqual`, `constexpr`, inferred types, fixed enums, attributes, literal separators and binary literals, UTF-8 literals, empty initialization, array/member designators, labels before declarations, compatible repeated tags, variadics without a named parameter, `__VA_OPT__`, `__has_embed` and `#embed` with a binary asset, `#elifdef`, and `#elifndef`. The hosted/runtime probes also cover atomics, overflow-checked arithmetic, bit counting, variable-length arrays, aggregate ABI, static compound-literal lifetime, and several preexisting C constructs needed by real programs. The 97-bit case is an explicitly wide target capability test: on a target with lower `BITINT_MAXWIDTH`, expect this case to fail, not proof of a universal C23 violation. Similarly, hosted library headers, the execution character set for the plain ASCII examples, and a local native execution environment are assumed.

The nested-VLA probe keeps a 256-byte-aligned array live across an 11-argument call and repeatedly leaves its scope. The VLA/nonlocal-exit probe checks that a parent array survives a child’s longjmp. The control-flow probe checks that break and continue drop only the exited scopes, including inside a switch and a for initializer.

## Initial x86-64 reference runs (original 47 inputs)

| Compiler | Strict syntax/diagnostic | Executed, default | Executed, -O2 |
|---|---:|---:|---:|
| GCC 16.2.1 20261122 | 47/47 | 26/26 | 26/26 |
| Clang 23.1.5 | 45/47 | 25/26 | 25/26 |

Flags: `-std=c23 -pedantic-errors`; the optimized run additionally uses `-O2`. Clang accepted the negative enum case with no diagnostic. The explicitly unsigned-char enum cannot represent −1 ([WG14 N3220](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3220.pdf), §6.7.3.3 constraints). Clang also rejected `(static int){9}`, a valid static-duration compound literal (§6.5.3.6), so its executable was not available. These host observations are not AIR backend measurements. Multi-declarator type inference is deliberately not a mandatory rejection: the draft makes underspecified declarations with multiple ordinary identifiers implementation-defined (§6.7.1 ¶12).


The native x86-64 ELF GNU non-local-jump differential (`air_c23_x64_gnu_nonlocal`)
uses the GCC five-word `__builtin_setjmp` buffer, not the libc `jmp_buf` ABI.
AIR supports direct statement/return uses and controlling conditions (optionally
negated or compared with an integer constant). `__builtin_longjmp` requires
an integer constant `1`. The destination must be a live, older activation on the
same thread; the builtins do not save signal masks. See the [GCC builtin
contract](https://gcc.gnu.org/onlinedocs/gcc/Nonlocal-Gotos.html). Capturing in an `ms_abi` definition,
combining a capture with a local VLA or nonvolatile inline-asm register state,
and generating nonstandard stack layouts or CET shadow-stack code are not supported.
The mixed GCC/AIR test covers both jump directions, two live pads from the same
site, dynamic stack restoration, forced nonvolatile-register clobbers in skipped
frames, ELF unwinding after the second return, and pthread termination.
