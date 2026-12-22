# Upstream Clang C23 compatibility lane

The small proposal-corpus runners below are unchanged. For the separate
[complete external clang/test checkout and full RUN-script audit](FULL.md),
use full.py; do not substitute the 37-file proposal corpus for that checkout.

Run from the root of AIR:

```sh
python3 tests/c23/clang/run.py --compiler clang --json /tmp/c23-reference.json

```

This replays every explicit `-std=c23`, `-std=c2x`, or GNU23 equivalent
in upstream [clang/test/C/C23](https://github.com/llvm/llvm-project/tree/392dfff97d29b59d77e5cac6d4b6ef2585fe7117/clang/test/C/C23)
at **llvmorg-23.1.5**, commit `392dfff97d29b59d77e5cac6d4b6ef2585fe7117`.
The manifest includes all 37 C sources, all five fixture files, and Clang's
license (Apache-2.0 WITH LLVM-exception). This small, unmodified corpus ships
in `upstream/` with its notice and license; default runs need **no network**. No whole LLVM build is needed.
Python 3.9+, the candidate's Clang-compatible cc1 frontend and builtin headers,
and a matching LLVM FileCheck are required.

To use a separate checkout, supply `--source-dir /path/to/llvm-project`.
To download an independent copy, use `--fetch-only --cache-dir /path/to/cache`;
omit `--fetch-only` to test that copy too. Raw GitHub/API rate limits may
affect optional downloads, not the bundled tests. Every referenced file must
match its SHA-256, including when using the bundled or an existing checkout.
Use `--filecheck` or
`--resource-dir` for installations not on PATH or with separate resource
headers. A failed fetch, missing input, timeout, or test mismatch is **not**
a pass.

The runner expands the original RUN line's `%clang_cc1`, `%s` and `%S`
substitutions. It uses the tested driver with `-cc1` and lit-style builtin
include search paths, retaining original verify prefixes, warning switches,
target triples, auxiliary files and FileCheck arguments. It validates that the
candidate accepts an expected error, rejects a missing expected error, and
that FileCheck detects a deliberately mismatched input. No external shell RUN
script is evaluated and no generated C program is executed.

**What is counted:** 44 RUN lines from 37 files. The 26 RUN lines for other
language modes, including the default mode, are excluded. This is the entire
C23 *proposal directory in C23 modes*, not the entire LLVM regression suite,
a complete C23 conformance test or a general GCC/Clang driver-flag suite.

| Original observable | Matched Clang 23.1.5 reference (x86_64-pc-linux-gnu) |
| --- | ---: |
| Compiler diagnostics including `-verify` | 34/34 |
| Preprocessor output with FileCheck | 2/2 |
| AST dump with FileCheck | 2/2 |
| LLVM IR text with FileCheck | 6/6 |

The legacy reference driver on the local `c23/clang-reference` branch can also use this runner; these commands then exercise its **delegated cc1 frontend interface**. The independent aircc frontend does not accept Clang-only cc1 flags.
None are evidence for AIR object generation, target ABI, linking, execution,
or a diagnostic implemented independently of Clang. Use separate object and
runtime tests to establish that.

## Standalone AIR frontend

```sh
python3 tests/c23/clang/native.py \
  --compiler build/aircc --json /tmp/c23-native.json
```

This runs the same SHA-256-verified corpus with the standalone AIR frontend
on x86-64 Linux. It does not invoke Clang. It translates only the supported
C dialect, language, target, preprocessing, include-resource and freestanding
options; it does not silently drop unsupported warning flags. Clang AST and
IR checks, Clang-extension-specific cases and unsupported flag combinations
are reported as skips. A separate 26 RUN lines outside C23/GNU23 are skipped.

Diagnostic matching uses the enabled verify prefixes, expected severity, source
file, line (including offsets and named markers), multiplicity and compiler
exit status. It does **not** compare implementation-specific prose, columns,
or ordering. The n2886 annotation in its inactive pre-C23 branch is excluded.
A compiler that stops after the first error does not pass a test that requires
multiple errors. For preprocessing, the harness runs the original FileCheck
on stdout, including strict whitespace when requested. A skip is never a
pass, failures exit nonzero, and no generated process is run.

Initial standalone baseline: **6/17 diagnostic and 0/2 preprocessing RUN
lines passed**. Twenty-five additional C23-mode RUN lines were skipped.
The Unicode preprocessing case stopped at the Unicode pragma, and the
variadic-macro FileCheck case differed in formatting (`S foo;` versus
`S foo ;`). Other mismatches include missing diagnostics and differences
in builtin or system headers. These are comparison results, not a complete
ISO C23 conformance score.
