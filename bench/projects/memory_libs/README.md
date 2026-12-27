# Optional LMDB, PCRE2 and libxml2 workloads

This runner is separate from the default project matrix. It needs Linux,
Python 3.11+, Git, GCC, GNU `ar`/`size`, CMake and Ninja. Source checkouts and
all generated files stay **outside** the AIR checkout. Use a disposable
directory with adequate free space for larger databases and XML trees.

```sh
tool=bench/projects/memory_libs/run.py
python3 "$tool" --source-root /tmp/air-memory-sources --prepare
# Recommended: compile upstream's own drivers now; run the printed commands later.
python3 "$tool" --source-root /tmp/air-memory-sources --out /tmp/air-upstream-tools \
    --upstream-tools --build-only --cc "$PWD/build/aircc" --opt O2
# Optional supplemental correctness smoke, only when you want to execute it:
python3 "$tool" --source-root /tmp/air-memory-sources --out /tmp/air-mem-smoke \
    --size smoke --cc "$PWD/build/aircc" --opt O2 --rounds 1
```

Omit `--cc` for GCC alone. `--project` may be repeated in both preparation and
run commands. Each run needs a fresh output directory. Set `--opt O3` for a
separate tier, `--cpu N` to choose an allowed logical CPU, and `--count N`
to override the number of records, regex subjects, or XML rows (power of two
from 512 to 1,048,576). All compilation and execution by this runner is serial.

| Project | Pinned upstream release | Default smoke / full | Timed phases and checks |
| --- | --- | --- | --- |
| [LMDB](https://github.com/LMDB/lmdb/tree/LMDB_0.9.33) | LMDB_0.9.33, OpenLDAP Public License | 2,048 / 262,144 records | Insert deterministic permuted 4-byte keys and 64-byte values in a write transaction; run two lookup passes; walk the B+tree cursor in byte-sort order. Check tree count/depth and every key/value. |
| [PCRE2](https://github.com/PCRE2Project/pcre2/tree/pcre2-10.44) | 10.44, BSD-style license | 2,048 / 262,144 subjects | Repeatedly compile/free three fixed patterns; match deterministic subjects against all three using the ordinary 8-bit matcher; verify match vs no-match, full spans, capture count/offsets and checksum. `pcre2_config` must confirm **JIT off**. |
| [libxml2](https://gitlab.gnome.org/GNOME/libxml2/-/tree/v2.12.8) | v2.12.8, MIT | 2,048 / 131,072 rows | Generate one local XML buffer; parse its DOM, evaluate XPath and check every selected value in order, and free the document. Independently parse the same buffer via SAX and check start/end, row and value counts. No external documents. |

LMDB creates a fresh environment for each observation, uses `MDB_NOSYNC` and
`MDB_NOMETASYNC` in a single process, and closes it before removal. This is a
**memory/page-cache workload, not durable commit or crash-recovery testing**.
Its timed loops include deterministic payload construction/validation. PCRE2
subject and XML input construction are outside timed phases; the XPath phase
includes retrieval and checking of selected content. For stress use full or a
size sweep instead of claiming tiny smoke runs as performance measurements.

## Upstream drivers (recommended: build now, run later)

Add `--upstream-tools --build-only` to prepare all official drivers without
running their programs or timing the supplementary cases:

```sh
python3 "$tool" --source-root /tmp/air-memory-sources --out /tmp/air-upstream-tools \
    --upstream-tools --build-only --cc "$PWD/build/aircc" --opt O2
```

For each successful arm the CLI prints the exact command to use later and
saves it in `results.json` under `upstream_tools`. Driver and supporting C
files use the tested compiler, not a host substitution; GCC links the exact
target-built archive. Driver compilation failures are reported separately.

* **LMDB:** the release's `libraries/liblmdb/mtest.c` is an original smoke/
  exerciser with a time-seeded random count, **not** a stable standalone speed
  benchmark. Run it in an empty directory containing `testdb/`; then use
  the matching `mdb_stat` on that DB. Its output is not an exact cross-run
  oracle. Use the supplementary deterministic larger LMDB workload for
  reproducible insertion, lookup and scanning.
* **PCRE2:** use the unchanged `pcre2test` executable, compiled including
  its private diagnostic helpers and the upstream POSIX shim with the same
  compiler as pcre2-8. JIT stays disabled. `pcre2test -8 -tm 1
  <sources>/pcre2/testdata/testinput1` uses the project's timing mode on
  its **original general test input** (the same file used by `RunTest`),
  not an invented official speed corpus. Choose a higher repeat count for
  timing later. Output includes deliberately non-matching/error test cases;
  a successful timing invocation is not a full upstream test-suite result.
  The runner also builds the release's `pcre2grep` with that compiler and
  archive for [history replay](../large_apps/README.md#history-replay).
  It links zlib and bzip2 when enabled by the upstream configuration.
* **libxml2:** the original `xmllint --nonet --noout --timing FILE` reports
  parse/free timings. The pinned `test/XPath/docs/simple` is a *tiny smoke
  input*, not a performance result. For a separate XPath run use
  `xmllint --nonet --timing --xpath 'count(//*)' FILE`, or point the same
  tool at a representative larger XML document. The generated deterministic
  DOM/XPath/free/SAX workload above remains separate.

## What exactly is compiled?

`SOURCES.tsv` locks release tags to full commit IDs. Preparation checks that
the tag resolves to the pin and refuses modified, generated, ignored or other
extra files in each checkout. At run time the check is repeated. For LMDB the
two upstream library C files are used. PCRE2 and libxml2 are configured once
per case with **host GCC**, out of tree, to produce configuration headers and
the official static target's translation-unit list; the configure probes are
not target-compiler feature tests. PCRE2 uses its upstream distributed default
character tables, not locale-generated ones. libxml2 enables its standard
tree/XPath/SAX support and disables HTTP/FTP, Python, external compression,
iconv/ICU and modules; no XML tool executable is part of these runs.

The runner replays the **complete C source list** of the selected upstream
static target with **each** engine compiler. It retains per-TU configuration
defines/undefines, include paths and pthread flags, sets the same GNU C17
dialect, optimization tier, `NDEBUG` and FP contraction policy, and does not
inherit host warning/optimization flags. It uses no precompiled system copies
of these libraries. The tiny fixed C harness is compiled **once with GCC** and
hashed, then linked with each target-built archive by the same GCC driver
against system runtime libraries. A failed TU means no archive, executable,
or speed result for that engine. Link errors are distinct from TU failures.

The native reference is mandatory. Each workload enforces its own invariants
and records a GCC oracle once; every measured run must match that exact output.
Library data, temporary DB files and phase base state are recreated per
invocation. A repeatable shuffle intersperses an additional GCC A/A sample in
every round. Invalid and timed-out cases remain in `results.json` and give a
nonzero exit. The output directory includes configure/build/link logs, fixed
harness hashes, all source/command/object hashes for compiled TUs, per-TU and
aggregate compile wall and CPU time, peak TU RSS, summed engine .text bytes,
and raw wall/CPU/RSS per workload phase. RSS is process high-water KiB at the
end of the phase, not memory allocated by that phase. Compare like phase with
like phase and inspect A/A noise; a single round is a correctness smoke test,
not a compiler ranking.
