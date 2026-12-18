# Complete upstream Clang test tree, native AIR audit

This is the full [LLVM release's clang/test tree](https://github.com/llvm/llvm-project/tree/392dfff97d29b59d77e5cac6d4b6ef2585fe7117/clang/test),
not just its C23 proposal directory. The official llvmorg-23.1.5 annotated tag
604d7ddfacefc074968a9ba0d88c667ab31b42bd peels to commit
392dfff97d29b59d77e5cac6d4b6ef2585fe7117. Keep it in a separate upstream
checkout; do not commit its source or a generated report to AIR.

    llvm=/path/to/llvm-project-23.1.5
    git clone --depth=1 --filter=blob:none --sparse \
      --branch llvmorg-23.1.5 https://github.com/llvm/llvm-project.git "$llvm"
    git -C "$llvm" sparse-checkout set clang/test clang/lib/Headers llvm/utils/lit
    test "$(git -C "$llvm" rev-parse HEAD)" = 392dfff97d29b59d77e5cac6d4b6ef2585fe7117

    python3 tests/c23/clang/full.py --source-dir "$llvm" \
      --aircc /path/to/build/aircc --air-include "$PWD/tools/c23/frontend/include" \
      --clang /usr/bin/clang --filecheck /usr/bin/FileCheck \
      --jobs 8 --json /tmp/air-clang-full.json

Use --inventory-only to classify without needing compilers or FileCheck.
Use --air-frontend if the real native ELF frontend is not adjacent to
aircc. Any replay failure causes exit 1, with results still in the report.
Run full_test.py or the air_c23_clang_audit_harness CTest for fast
translator controls without the external checkout.

## Scope and outcome

At the release pin, all **30,717** tracked files in clang/test were
materialized (none missing); **10,810** have the .c suffix, across **50**
top-level groups. File counts include helper inputs. The largest groups
include CodeGen (5,769 .c files), Sema (1,163), Driver (1,034),
Preprocessor (321), Parser (114), and Lexer (83). Under clang/test/C,
the tracked file counts are C2y 48, C23 42 (37 .c sources), DRs 28,
C99 20, and C11 16.
The scanner audited **91,427** recognizable logical RUN commands across
**25,000** files, joining continuations. This is a RUN-script inventory,
not a count of lit test cases.

First audited baseline: AIR 23fda20, Clang and FileCheck 23.1.5,
x86-64 Linux.

| Observable | PASS | FAIL |
| --- | ---: | ---: |
| Original verify diagnostics: severity, location, literal message and multiplicity | 117 | 379 |
| Original FileCheck controls applied to native preprocessing | 23 | 32 |
| Original compile-only exit-code controls | 24 | 16 |
| Total replayed | **164** | **427** |

**90,836 SKIP**. The explicit C23 aliases (C23/C2x) account for 20 PASS,
62 FAIL and 312 SKIP; explicit GNU11 accounts for 0 PASS, 3 FAIL and 31 SKIP.
The JSON has per-run commands, target, C mode, oracle, status, reason and
diagnostic detail. The much larger mainstream -std-omitted group uses
GNU17, the pinned oracle's default C dialect.

The audit maps a conservative subset of independently runnable Clang C
frontend invocations. It uses actual Clang -verify as the reference,
then checks that the native diagnostic matcher also accepts that same
oracle's diagnostics before it scores the candidate. POSIX extended
regular expressions embedded in ordinary `-verify` annotations are checked
with `grep -E` in the C locale; surrounding text, diagnostic locations,
severity, and multiplicity remain assertions. Nonportable regex constructs,
other unsupported annotations, and failing original controls are SKIP,
not a native PASS. FileCheck runs the upstream directives
verbatim, with recognized original flags, rather than checking an invented
substring. Separate canaries reject the wrong diagnostic at the right line,
reject missing preprocessing output, and run a known-positive control.
The candidate is an ELF aircc plus ELF frontend, both fingerprinted, with
PATH traps for common external C frontend binaries. It is never the Clang
reference path. Both frontend comparisons are compile-only; the runner
does not evaluate shell commands or execute compiled test code.

Cross-target cases, known-unsupported or unknown lit configuration predicates,
multistage shells and fixtures, Clang-only driver options, and LLVM IR/AST,
backend, runtime, and C++ cases are explicitly skipped with a reason.
Checking a native equivalent of Clang's LLVM IR would be a separate,
test-specific assertion, not a pass of its existing check. A small actual
replay amid a large inventory does not constitute passing check-clang,
full Clang equivalence, or complete ISO C conformance.
