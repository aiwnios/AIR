# Independent C frontend: unchanged project gates (Linux/x86-64)

These are *compiler-under-test* runs of the original AIR frontend. They do not
use an external C frontend. A passing stock GCC control does not
count as an AIR success.

Use a frozen AIR revision, not a driver importing Python modules from an active
working tree. The following build uses the host C compiler to build **the AIR
toolchain itself**, never to compile project target sources:

```sh
export AIR_SRC=$PWD
export TMPWORK=$(mktemp -d)
REV=$(git -C "$AIR_SRC" rev-parse HEAD)
printf '%s\n' "$REV" > "$TMPWORK/revision"
mkdir "$TMPWORK/src"
git -C "$AIR_SRC" archive "$REV" | tar -xf - -C "$TMPWORK/src"
cmake -S "$TMPWORK/src" -B "$TMPWORK/build" -DAIR_BUILD_C23=ON \
  -DAIR_BUILD_TOOLS=ON -DAIR_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$TMPWORK/build" --target aircc -j4
CC_AIR=$TMPWORK/build/aircc
GATE=$AIR_SRC/tests/c23/realbuild/clean_project_gate.py
```

Supply local Git repositories containing the pinned commits; the harness
exports exactly that tree by `git archive`. No network or edits to the project
source are required. Each invocation needs its own **new** output directory.
The Linux archive plus build uses approximately 2 GB on disk per run.
Use Python ≥3.11, CMake, GCC, GNU binutils, strace, Linux kernel build
prerequisites and `qemu-system-x86_64` (TCG works without `/dev/kvm`).

```sh
python3 "$GATE" tinycc --repo /path/to/tinycc --baseline --out "$TMPWORK/tcc-gcc"
python3 "$GATE" tinycc --repo /path/to/tinycc --cc "$CC_AIR" --out "$TMPWORK/tcc-air"
python3 "$GATE" linux --repo /path/to/linux --baseline --out "$TMPWORK/linux-gcc"
python3 "$GATE" linux --repo /path/to/linux --cc "$CC_AIR" \
  --cc-arg=-fgnuc-version=5.1.0 --out "$TMPWORK/linux-air"
```

TinyCC `79ba990875c3c316f8cd06672896063e38f40887`: runs upstream configure,
`make ONE_SOURCE=no`, verifies the actual native executable's objects plus all
`libtcc.a` members came from successful compiler invocations, then `make test`.
The latter runs the *resulting TinyCC compiler*; that is the program being tested,
not a fallback compiler. The configure script is called by relative path to avoid
TinyCC's own backtrace tests truncating long absolute fixture names.

Linux `adc218676eef25575469234709c2d87185ca223a` (v6.12): `tinyconfig`, x86-64
with serial console, native ELF execution and initramfs, then `olddefconfig`
and `bzImage`. Both arms pin a GNU11 fallback standard because 6.12's x86 boot
decompressor has no explicit dialect and modern GCC otherwise defaults to GNU23.
In candidate mode, the explicit GCC compatibility option enables Kconfig's
preprocessor version probes; it does not substitute GCC for AIR. Kbuild HOSTCC
may compile host generators. Target C compiler receipts must match Kbuild's
`.cmd` files, with separate accounting for recognized host tools and no borrowed
target `.o` files. QEMU must boot the generated image and run the test init as
PID 1. Seeing `Linux version` or even `Run /init` is not a pass; the init must
check `getpid()` and write its exact marker to the serial console.

`build.log`, `report.json`, `invocations/*.json`, `traces/*` and (on a kernel
boot) `boot.log` capture the stage reached, compiler flags, output, subprocess
provenance and artifact digests. Candidate `strace` covers compiler children
and successful file opens. External C compilation, Clang, cc1, chibicc, `llvm2air`, `.ll`, `.bc`,
LLVM library loads and legacy external `airc` codegen disqualify a candidate.
The expected sequence is `airc23-fe --emit-air-asm -o file.s` (AST → own typed
CIR → in-process AIR C API), followed by GNU as consuming **that same** file.s.
GNU ld links the objects. A hosted GCC driver may supply CRT search paths only
for a strictly object-only link, and GNU ld must appear in that trace.
Reports from the earlier LLVM-IR transport are not results for this direct gate.
These are toolchain/provenance checks, not a sandbox against malicious compilers.

### Self-built compiler and 64-bit PVH boot

Use `--bootstrap-proof /path/to/self-host/report.json` to require matching
fixed-point stage 3 native driver and frontend hashes. The wrapper takes its
bundled headers from the proved source export, clears other toolchain overrides,
and verifies the executed driver and frontend receipts during the actual build.

```sh
python3 "$GATE" linux --linux-boot=pvh --repo /path/to/linux --baseline \
  --out /tmp/air-linux-pvh-gcc
python3 "$GATE" linux --linux-boot=pvh --repo /path/to/linux \
  --cc /path/to/self-host/stage3/aircc \
  --bootstrap-proof /path/to/self-host/report.json \
  --cc-arg=-fgnuc-version=5.1.0 --out /tmp/air-linux-pvh
```

This selects `CONFIG_HYPERVISOR_GUEST=y` and `CONFIG_PVH=y`, builds the
upstream x86-64 `vmlinux` ELF, checks provenance for its PVH target object as
well as core kernel objects, and boots the ELF under QEMU to the same PID 1
oracle as above. It is an alternative boot protocol, not legacy `bzImage`
coverage. In particular it excludes the latter's 20 real-mode i386 C setup
translation units. Neither gate accepts GCC-built target objects.

## AIRcc CI: native tests and real-project correctness

The AIRcc workflow runs on pushes to main, pull requests targeting main, and
manual dispatch. It explicitly enables AIR_BUILD_C23, runs the native C23
CTest suite and the mixed-compiler ABI checks, verifies a three-stage native
fixed point, and uses that stage-3 AIRcc for the project gate.

The project gate archives pinned, unmodified upstream sources (see
project_smoke/SOURCES.tsv) and checks SQLite scans and indexed queries,
portable xxHash, zlib, LZ4, Lua, KissFFT, QOI, stb image resizing, minimp3,
and cJSON. Native and GCC outputs must match (a relative tolerance applies
only to KissFFT); the native translation units use the same strace
proof as the TinyCC gate. For TinyCC the unchanged upstream build and
make test use the existing provenance gate; the host GCC control cannot
count as an AIR pass. Only the shared system/link support comes from GCC
on the AIR side.

Run the project suite locally with a bootstrapped compiler:

    python3 tests/c23/realbuild/project_smoke.py \
      --cc /path/to/host-gate/stage3/aircc \
      --bootstrap-proof /path/to/host-gate/report.json \
      --cache /tmp/aircc-project-source-cache --out /tmp/aircc-project-results --jobs 2

Omitting the proof is supported for local iteration with an absolute
AIRcc path. The destination must be new. Source acquisition needs Git/network
unless the pinned revisions already exist in the cache (a directory of Git
repositories named by project). Also required: GCC, GNU binutils, Python 3.11+,
Tcl and strace. This is native Linux x86-64 correctness coverage. It does not
gate on timing or claim to replace the full upstream GCC/Clang test suites.

### SQLite compile memory regression

The Linux x86-64 memory gate compiles the official SQLite 3.46.1 amalgamation
with native AIRcc, `-O2`, and the same feature flags as the correctness gate
above. The archive is verified against a pinned SHA-256 before extraction.
The compiler and its descendants inherit a per-process 768 MiB address-space
limit. A successful compile must also peak at or below 512 MiB RSS, measured
by Linux child accounting, and finish within 90 seconds. This runs as one
serial compile, not a timing benchmark or a budget for all SQLite builds.
These limits leave headroom over the measured ~199 MiB and reject the
pre-fix ~1.34 GiB recursive type-registration regression.

From the monorepo root, using the standalone AIRcc build:

```sh
curl -fL https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip \
  -o /tmp/sqlite-amalgamation-3460100.zip
python3 tests/c23/realbuild/sqlite_memory_gate.py \
  --aircc build-aircc/aircc --sqlite-zip /tmp/sqlite-amalgamation-3460100.zip
```

With a predownloaded archive the gate runs offline. It links the generated
object with a small hosted C probe and checks a query result. The host compiler
never compiles the SQLite source. The quick `air_reflect_recursive_graph`
CTest separately guards recursive descriptor identity without any download.

For an AIRcc build configured with `-DAIR_ENABLE_REFLECTION=ON`, repeat the
same command with `--reflection` to test whole-translation-unit descriptor
collection under the same budgets. CI runs both commands serially, in
separate processes for independent peak RSS, and requires the explicit mode
to produce a valid ARRF reflection registry as well as a working SQLite object.

## AArch64 compiler corpus (`air-arm64.yml`)

`tests/c23/realbuild/arm64_regression.py` compiles the pinned corpus in
`arm64_regression/CORPUS.tsv` (Lua, zlib, TinyCC, cJSON, xxHash) with every
available compiler arm, requires the produced programs to agree on stdout,
and records `.text` size, binary size, compile CPU and runtime per arm as
`receipt.json` plus a Markdown table.

The C23 compiler is still x86-64-host-only, so the `AIR AArch64` workflow
builds a static AIRcc on an x86-64 runner, then runs it under `qemu-x86_64`
on the native ARM64 runner while targeting `aarch64-linux-gnu`; the corpus
binaries it produces run natively. Native GCC, Clang and TinyCC (package or
source build) form the comparison arms. AIR's own AArch64 backend tests run
natively in the same workflow.

On an ARM64 host with AIRcc available:

```sh
python3 tests/c23/realbuild/arm64_regression.py \
  --out arm64-corpus-receipt --cc-air /path/to/aircc \
  --cc-gcc gcc --cc-clang clang
```

Cross-checking from an x86-64 host (foreign host allowed, corpus binaries
run under QEMU) uses `--cc-gcc aarch64-linux-gnu-gcc`,
`--cc-clang "clang --target=aarch64-linux-gnu"`,
`--link-cc aarch64-linux-gnu-gcc` and
`--run-prefix "qemu-aarch64 -L /usr/aarch64-linux-gnu"`.
