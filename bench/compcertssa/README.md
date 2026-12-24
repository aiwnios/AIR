# Native AIRcc / CompCertSSA comparison

This standalone microbenchmark compares seven ordinary C kernels. It requires a working native x86-64 Linux AIRcc build, [CompCertSSA](https://compcertssa.gitlabpages.inria.fr/) with `-ssa on` and `-ssa off`, GCC, GNU binutils, and Python 3 (standard library only). Stock CompCert is not a substitute for CompCertSSA: the script checks the documented SSA switch before building anything. The CompCertSSA v3.9-ssa release was used for the initial experiment. Obtain it separately from its official project and comply with its license. Neither the compiler nor its sources are included or downloaded by this benchmark.

## Run

From the AIR repository root:

```sh
python3 bench/compcertssa/run.py \
  --aircc /path/to/aircc \
  --compcert /path/to/compcertssa/ccomp \
  --out /tmp/air-ccssa-smoke \
  --native --check-only
```

This compiles every selected arm, records versions, emitted objects, assembly, and symbol sizes, and runs its correctness checks without running the runtime timing loop. Compile and link measurements are still recorded. `--out` must be a new directory; prior evidence is never overwritten. The full experiment, with optional affinity to one available logical CPU, is:

```sh
python3 bench/compcertssa/run.py \
  --aircc /path/to/aircc \
  --compcert /path/to/compcertssa/ccomp \
  --out /tmp/air-ccssa-timing \
  --cpu 2 --native --compile-rounds 16
```

Replace `2` with a CPU suitable for measurement, or omit `--cpu` to leave affinity unchanged. Idle the host first, avoid simultaneous compilations or benchmarks, and keep the CPU/power configuration constant. `--gcc`, `--objdump`, and `--nm` select external tool binaries. `--profile o2`, `--profile o3`, or `--profile all` selects a matrix; all is the default. `--kernel map_mix --kernel reduce_sum` times just those kernels. `--reps` sets the number of repeated calls per process (default 4096); `--rounds` overrides the default runtime rotation. `--compile-rounds` controls repeated compilation of the single seven-kernel translation unit for each arm (default: one measured build). Compilation order rotates; use a multiple of the number of built arms for position balance. For stable evidence, use a whole number of rotations and sufficiently many repetitions rather than a quick run. `--check-only` runs all 2,304 checks per built arm regardless of kernel selection.

### Custom matrix

Select just the compiler/optimization arms you want, using repeatable `--arm` options. The first is the baseline unless `--baseline` names another selected arm. A duplicate baseline A/A run is always added. Unselected compilers need not be installed (GCC is still required for the driver and oracle). For example, test AIR O2 vs O3 on two kernels without CompCertSSA:

```sh
python3 bench/compcertssa/run.py \
  --aircc /path/to/aircc \
  --out /tmp/air-o2-o3 \
  --arm air-o2 --arm air-o3 --arm air-o3-native \
  --baseline air-o2 --kernel map_mix --kernel reduce_sum
```

Use `--check-only` to verify a custom matrix without timing. Custom results appear under `runtime_profiles.custom` in `results.json`. Explicit `--arm air-o3-native` selects the native ISA; `--native` is for the preset O3 matrix only. See all arm names in the table below.

## Configurations

| Arm | Kernel compiler flags |
| --- | --- |
| `cc-off` | CompCertSSA `-O2 -ssa off` |
| `cc-on` | CompCertSSA `-O2 -ssa on` |
| `gcc-o2` | GCC `-O2 -std=c99` |
| `air-o2` | AIRcc `-O2 -std=c99` |
| `air-o2-off` | AIRcc O2, `--no-air-loop-vectorize --no-air-vector-ssa --no-air-frame-slp -fno-slp-vectorize` |
| `air-o2-on` | AIRcc O2, `--air-loop-vectorize --air-vector-ssa --air-frame-slp -fslp-vectorize` |
| `air-o3` | AIRcc `-O3 -std=c99` |
| `air-o3-native` | AIRcc O3, `-march=native` (only with `--native`) |

The `o2` timing profile uses `cc-off` as baseline, a duplicate A/A run of the *same* binary, `cc-on`, `air-o2`, `air-o2-off`, and `gcc-o2`. `air-o2-on` is also checked and its object hash is compared to default O2; it is not separately timed. The `o3` matrix uses `air-o2` as baseline with its duplicate A/A arm, `air-o3`, optionally `air-o3-native`, `cc-on`, and `gcc-o2`. The baseline configurations use the compilers' default x86-64 ISA. The native arm explicitly permits host instruction extensions and must be labeled separately; it is not an ISA-matched comparison against the baseline GCC/CompCertSSA arms.

## Workload and correctness

- `map_add`: contiguous 32-bit modular addition.
- `map_mix`: constant multiply, add, and 32-bit rotate idiom.
- `reduce_sum`: modular 32-bit sum.
- `reduce_dot`: modular 32-bit dot product.
- `byte_count`: narrow unsigned byte comparison against an `int` key, including out-of-range keys.
- `recur`: serial arithmetic recurrence.
- `branch_fold`: input-dependent branch with modular accumulation.

The same `kernels.c` is compiled in every arm; the driver and independent GCC oracle object are compiled once and linked with every candidate separately. Eight offsets, 18 trip counts (including zero, vector-boundary-adjacent, and 65,536), and ten signed comparison keys exercise correctness. For maps the entire destination, including untouched surroundings, is compared to the oracle; scalar returns are compared exactly. The random generator is deterministic with a fixed seed. Buffers are initialized, arrays passed to `restrict` parameters are distinct, and arithmetic intentionally wraps unsigned values. The test target is LP64 with 32-bit unsigned `int`.

Each timed invocation uses 65,536 elements and repeatedly calls one separately compiled kernel while accumulating a checksum. The checksum is printed outside the timed interval. Each arm must have passed the oracle checks before timing; the script also rejects any timed checksum mismatch. `CLOCK_MONOTONIC` measures kernel-call wall time including the common driver loop, but excluding process startup, initialization, and output. Compile and link measurements are separate; hardware counters are not collected. The arrangement is a small synthetic matrix, not a representative application-wide performance suite.

## Compile and link measurements

The compile comparison measures the same complete `kernels.c` translation unit (seven functions) using `-c`, including the compiler driver, preprocessing, code generation, assembler, and process-launch overhead, excluding linking. `time.perf_counter()` measures wall time around the process; where supported, differences in `getrusage(RUSAGE_CHILDREN)` report child user and system CPU time (their sum is child CPU). Compilation rounds rotate the order, retain each raw time and object SHA-256, and report medians. One round is just one observation, not a controlled statistical comparison. Repeat on an idle host before drawing performance conclusions; the small translation unit is particularly sensitive to launch overhead. Common oracle/driver compilation is measured separately and excluded from the per-compiler comparison. One common GCC link is measured separately for each final object. The final object in each arm is fully checked; repeated object hashes indicate whether the repetitions produced identical objects. `--cpu` also pins measured compile and link processes if supplied.

## Output

- `results.json` contains selected controls, matrix arms, source/tool/object SHA-256 digests, tool versions, exact build flags, correctness reports, repeated-object hash agreement, raw compile wall/user/system/total CPU measurements and medians, common-driver/oracle build times, and separate link timing. If a runtime profile was run, `runtime_profiles` includes every raw observation (`kernel`, `round`, `position`, `arm`, elapsed seconds, checksum), per-kernel median milliseconds, median within-round ratios, A/A ratio range, and equal-weight geomean.
- `commands.json` contains the exact invocations. Per-arm `*.compile-*.log`, `*.link.log`, `*.check.log`, `*.asm`, `*.nm`, objects, and executables preserve concrete evidence. Keep these in the selected output directory, not in the repository. There are no CSV outputs or checked-in result artifacts.
- The terminal prints readable compile/link and runtime summary tables. Each full cyclic runtime rotation balances every arm's position; incomplete rotations are explicitly warned about. A/A variability helps distinguish meaningful changes from measurement noise. Runtime ratios and geometric means are calculated from median within-round ratios, not pooled elapsed time. Ratios above 1 are slower, below 1 are faster. The geometric mean covers the selected kernels only, not a general compiler speed score. Examine the A/A range and individual workloads before claiming an improvement.
