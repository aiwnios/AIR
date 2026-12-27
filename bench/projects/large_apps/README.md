# Large application benchmarks (optional, Linux x86-64)

This directory adds **Git, Valkey and CPython** without adding them to the
default AIRcc project matrix. Use `upstream` for the projects' **own**
benchmarks. Use `run` for supplementary correctness probes. No scores or
third-party source trees are committed here. No benchmark or server runs on
checkout. Executing `prepare` is the only step that downloads anything.

| Application | Official release and immutable commit | Primary workload |
|---|---|---|
| Git | 2.48.1, `f93ff170b93a1782659637824b25923245ac9dd1` | Unmodified `t/perf/p0001-rev-list.sh`, `p4000-diff-algorithms.sh`, `p5302-pack-index.sh` (history, patch generation, index-pack). Uses Git's own best-of-N format and shell test helpers. |
| Valkey | 8.0.2, `d6a2f561e2751d4ab246ad084e4fa185526fa479` | The release's `valkey-benchmark` client: SET/GET, random keyspace, 64-byte values, fixed seed 47937, one client, pipeline 1. Captures upstream CSV throughput and latency percentiles. |
| CPython | 3.15.3, `3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3` | Unmodified **pyperformance 1.12.0** Richards, DeltaBlue and n-body drivers (commit `74a5b03b4b97b51ae793d19691933852177d579f`). Run by each built Python, not the host interpreter. |

## Run later

From the AIR checkout (paths below are examples; `OUT` and `CACHE` must
be **outside the checkout**):

```sh
D=bench/projects/large_apps/driver.py
CACHE=/tmp/air-app-sources
OUT=/tmp/air-app-runs
AIRCC=/absolute/path/to/aircc
A=git                      # or valkey, cpython
python3 "$D" prepare --cache "$CACHE" --app "$A"
python3 "$D" build --cache "$CACHE" --out "$OUT/$A-gcc" --app "$A" \
    --label gcc-O2 --cc gcc --opt O2 --jobs 1
python3 "$D" build --cache "$CACHE" --out "$OUT/$A-air" --app "$A" \
    --label air-O2 --cc "$AIRCC" --opt O2 --jobs 1
python3 "$D" upstream --cache "$CACHE" --reference "$OUT/$A-gcc" \
    --candidate "$OUT/$A-air" --out "$OUT/$A-official" --scale smoke --rounds 1
```

Every build and results directory must be new. Source archives, dependencies
and benchmarks are verified by SHA-256 (`sources.json`, `support.json`) and
each arm gets a fresh extraction. Reference-only runs omit `--candidate`.
Choose `--scale full --rounds 5` and optionally `--cpu N` on an idle host
for actual measurement. **Smoke is not a performance result.** A reference
build is required; any failed or mismatched build cannot be used for timings.

### Prerequisites and what is measured

* Linux x86-64, GNU make, GNU binutils, Perl, a normal native build toolchain
  and libc development headers, zlib development files, host Git, Python
  3.12+ for the runner. Install GNU time at `/usr/bin/time` for Git t/perf.
  CPython's normal build dependencies are needed, including those for modules
  imported by pyperf. No system-wide installation is performed by this runner.
* Git builds the release's `all`, `t/helper/test-tool` and `GIT-BUILD-OPTIONS`
  targets. The raw `.result` files and per-script logs are retained. The
  release's fixed GCC-built Git creates a deterministic, local fast-import
  repository with **24 commits** (smoke) or **1,024** (full). Both versions
  operate on identical history; the fixture's input hash and HEAD are logged.
  This synthetic history is not the Git or Linux project history.
* Valkey builds both server and upstream benchmark with `MALLOC=libc`, TLS and
  systemd disabled. A **single reference-built upstream client** drives every
  arm. A fresh server is started per round in a private temporary directory,
  TCP port 0 (disabled), Unix socket permissions 0700, persistence disabled.
  Each operation issues 4,096 (smoke) or 1,048,576 (full) requests with a key
  range of that size; random requests do **not** imply all distinct keys are
  resident. Latency includes local client and transport, not just server CPU.
  To reduce the number of socket round trips, repeat `upstream` in a fresh
  directory with `--valkey-pipeline 64`. The default depth is one. The depth
  must divide the request count. Compare throughput at the same depth.
* CPython builds its normal executable **and extension modules** with
  `--without-ensurepip --disable-test-modules`. The pyperformance scripts are
  executed directly, not the whole suite. Pure pyperf 2.9.0 and its psutil
  6.1.1 manylinux x86-64 abi3 helper wheel are pinned, unpacked outside the
  source tree, and identical for both arms. psutil is a fixed instrumentation
  dependency, **not** presented as AIR-compiled app code. No virtualenv
  bootstrap, pip or metadata download occurs while running. Raw pyperf JSON
  contains upstream measurements/metadata. `--rounds` sets pyperf worker
  process count. Full scale uses calibrated loops, five measured values and
  one warmup per worker. Smoke fixes loops and values to one.
* The compiler wrapper records actual compiler arguments, exit status, cwd,
  per-process CPU/wall/RSS, compiler/binary digests, exact make/configure
  stages, successful C compile count, selected generated build support files
  and `.text*` bytes. Stage wall/CPU includes helpers and configuration.
  Per-invocation sums are not parallel elapsed time. The wrapper never
  substitutes GCC after a failed candidate compile. System libraries and
  host build tools are ordinary shared dependencies. `compiler.jsonl` includes
  failed feature probes; the **stage's exit status**, not every probe, decides
  build success. Failure receipts and logs are kept. Different upstream
  drivers report different metrics; **do not average them into one score**.

### Supplementary correctness and timing

```sh
python3 "$D" run --reference "$OUT/$A-gcc" --candidate "$OUT/$A-air" \
    --out "$OUT/$A-check" --scale smoke --rounds 1
```

These **additional** tests are original: Git hashes actual rev-list, diff and
pack-objects output; the Valkey client checks every SET/GET reply and key
count using an isolated Unix socket; Python executes deterministic dictionary
and graph workloads. Each case must match its reference digest before any
speed data are accepted. Seeded shuffled A/A/B rounds report per-case raw
samples and median within-round ratios. Official project benchmarks are kept
separate. Cloud fluctuations make fine speed rankings unreliable; report
the exact CPU/toolchain, affinity, host load, A/A spread and scale.

The CPython benchmark now uses the 3.15.3 maintenance release; the versioned
archive preserves existing 3.13.2 caches. For a host with a parallel OpenSSL
installation, pass `--openssl-pkg-config-path DIR` to the build driver or
`suite.py run` (for example `/usr/lib/openssl-3/pkgconfig` on Arch). The same
explicit directory is used for every compiler and recorded in the build receipt.

## History replay

This optional workload measures four stages of one job. All stages in an
arm use the same compiler and optimization tier. The fixed host client sends
the same bytes to each Valkey server.

1. Git generates zero-context patches in chronological order, including the
   root commit. The input is the same synthetic repository used by `t/perf`.
2. The upstream `pcre2grep` CLI extracts insertions and deletions using four
   captures. It links the tested PCRE2-8 library with JIT disabled.
3. Each built Python reconstructs the live rows, checks removed values and
   sorts surviving rows by update count, breaking ties by file and row.
4. A fresh Valkey instance receives HSET and ZADD for each row, then HGET
   and ZRANK. The client batches 128 rows at a time over a private Unix
   socket and checks every reply, including the rank of every tied entry.

From the AIR root, use new external directories and a logical CPU allowed
on the host. Add the OpenSSL option above to `suite.py run` where needed.

```sh
S=/tmp/air-history-sources
B=/tmp/air-history-builds
python3 bench/projects/suite.py prepare --source-root "$S" --suite large_apps --project pcre2
python3 bench/projects/suite.py run --source-root "$S" --out "$B" \
    --suite large_apps --project pcre2 --mode build-only --upstream \
    --aircc "$PWD/build/aircc" --opt O3 --jobs 4
python3 bench/projects/large_apps/history.py --apps "$B/large_apps" \
    --memory "$B/memory_libs" --out /tmp/air-history-run --scale full --rounds 7 --cpu 2
```

Full scale replays 1,024 commits and ranks 46,080 final rows. Omit
`--scale full` for a 24-commit smoke test. All arms warm up before timing.
Each round shuffles GCC, a second run of the same GCC binaries, and AIRcc.
Git, PCRE2 and Python must reproduce the GCC warmup SHA-256 at every stage
before the next stage runs. Valkey traffic is prepared once from that
verified snapshot. A mismatch fails the run and suppresses the summary.

To compare two AIR revisions in the same rounds, add
`--baseline-apps "$OLD/large_apps" --baseline-memory "$OLD/memory_libs"`
using an earlier suite build at the same optimization tier. The runner
checks the earlier receipts and adds the old AIR binaries to the shuffle.
Each stage reports `aircc_over_baseline`, the median of the paired elapsed
time ratios. A value of 0.80 means the new build took 20% less time.

`results.json` includes the fixture, binary and harness digests, raw wall
times, per-arm medians and median within-round ratios. Inspect the repeated
GCC ratio for noise. The sum covers the four sequential stages, including
file I/O, process startup for the first three stages and client reply checks.
It excludes fixture generation, hashing, packet construction and server
startup/shutdown. The sum describes this particular workload mix only.

### Comparing CPython interpreter dispatch modes

The default CPython recipe is unchanged. For an explicit interpreter comparison,
pass `--cpython-interpreter computed-goto`, `switch`, or `tail` to the build
command. The suite runner accepts the same option and applies it to **both** GCC
and candidate CPython builds. For example:

```sh
python3 bench/projects/suite.py run --project cpython --source-root "$CACHE_ROOT" \
  --out "$OUT/tail-suite" --aircc "$AIRCC" --gcc gcc --opt O3 --jobs 2 \
  --cpython-interpreter tail
```

The build receipt records the requested and effective mode, the three relevant
`pyconfig.h` macros, the configure command, and the number of named tail handlers
in `Python/ceval.o`. Tail mode uses upstream `--with-tail-call-interp`; unsupported
compiler capabilities cause a real build failure, never an attribute override.
A switch build still may contain an indirect jump after compiler lowering; the
harness checks the selected source mode, not a single disassembled instruction.

Both `upstream` and `run` reject different effective modes by default. To compare
interpreter designs intentionally, pass `--allow-cpython-mode-mismatch` and read
the per-arm mode labels in the result. Legacy standard Linux receipts without
mode metadata are treated as the historical computed-goto default; explicit
tail/switch flags in a legacy configure command take precedence. Run
`python3 -B bench/projects/large_apps/test_cpython_modes.py` for the offline
recipe and object-verification smoke test.
