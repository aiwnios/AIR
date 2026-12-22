# Native C IR validation

This page records earlier checkpoints. For the active snapshot see the
[current validation and remaining gaps](c23-status.md).

The first frozen original C → CIR → AIR round used AIR revision `5e1b87e`
on Linux x86-64. Earlier results from other compiler pipelines do not apply.

| Gate | Pass | Fail | Skip |
| --- | ---: | ---: | ---: |
| In-tree language checks | 98 | 12 | 0 |
| Pinned GCC subset | 51 | 140 | 3,802 |
| Pinned Clang proposal harness | 8 | 11 | 51 |
| Mixed-TU SysV basic, per optimization level (-O0 and -O2) | 14 | 26 | 0 |
| Mixed-TU SysV extended, per optimization level (-O0 and -O2) | 12 | 8 | 0 |

Separately, the frozen `837d39e` native pipeline compiled 9 of 11 TinyCC
objects when build errors did not stop the remaining jobs. Both misses
require x87 `long double` lowering. Neither a native TinyCC executable
nor a native Linux boot is verified. GCC's Linux boot is a control only.

Run `tests/c23/fixed_point.py --help` to reproduce the matrix with a
frozen compiler snapshot and pinned GCC source. Results from individual
preprocessing probes are documented [separately](C23_PREPROCESSOR_VALIDATION.md).

## Self-hosting checkpoint

Frozen revision `b95f53b` reached the native bootstrap fixed point on
Linux x86-64. Stages 1, 2 and 3 each compiled the 24 production C sources
(the C driver, frontend and AIR library), archived the AIR library and
linked both compiler executables. The gate checked that each compile used
the preceding stage's native driver and frontend and assembled its actual
output; only object linking used the hosted toolchain. Each built compiler
passed native execution, driver and preprocessor smoke tests.

All 27 artifacts (24 objects, archive, driver and frontend) were
byte-identical between stages 2 and 3. A repeat of the stage-0-to-stage-1
build also matched all 27 original stage 1 artifacts. Stage 1 and stage 2
need not match: for example, the GCC-built seed and AIR-built compiler
evaluate the emission helpers in some C argument lists in different
permitted orders, producing different but equivalent IR instruction orders.

```sh
python3 tests/c23/realbuild/self_host_gate.py \
  --repo . --rev HEAD --out /tmp/aircc-self-host
```

This verifies the bootstrap configuration and exercised tests, not
general C23 completeness. It is not evidence that Linux builds or boots.
