# Integration receipts

Branch `integrate/compiler-subtree-1222` in `~/workspace/AIR` (never pushed).
This is a historical record of the first import at `c052284`. Its CMake
result and benchmark used the old root sources, and the Bazel run did not
build AIRcc. Neither is validation of the authoritative compiler extraction.

## Stage SHAs

| Stage | SHA |
| --- | --- |
| Consolidation (mapped layout) | `4c1818f` |
| Replay `air-eff-patches-1222` | `d37de44` |
| Import `compiler/` subtree + manifest | `e34f723` |
| Pause receipt | `8506481` |
| Historical wrapper/build receipt | `c052284` |

## Import manifest

Source: Aiwnios `7588069f`, `compiler/` subtree, imported to `compiler/` at the
standalone AIR root. Per-file blob table:
`docs/compiler-import-manifest.tsv`.

- 1,586 source blobs
- 1,568 imported files with exact matching blob SHA
- 18 excluded product/runtime files (HCRT adapters/tests/benches and the
  TempleOS ABI harness/doc)
- 0 mismatches, 0 missing, 0 extra

## CMake suite

Commands:

```sh
cmake -S . -B /tmp/opencode/aircmake \
  -DAIR_BUILD_TESTS=ON -DAIR_BUILD_C23=ON -DCMAKE_BUILD_TYPE=Debug
nice -n 10 cmake --build /tmp/opencode/aircmake -- -j4
nice -n 10 ctest --test-dir /tmp/opencode/aircmake -j4
```

Result: **228/228 passed, 0 failed** (includes the AIRcc C23 suite).

## Bazel suite

Bazel needs the host JVM workaround `--host_jvm_args=-XX:+IgnoreUnrecognizedVMOptions`
on this machine. `hcrt_lto_test` is excluded because its HCRT runtime files are
intentionally not part of the standalone import; the monorepo Bazel package is
otherwise preserved.

```sh
bazel --host_jvm_args=-XX:+IgnoreUnrecognizedVMOptions build \
  --jobs=4 --noshow_progress -- //... -//compiler:hcrt_lto_test
bazel --host_jvm_args=-XX:+IgnoreUnrecognizedVMOptions test \
  --jobs=4 --test_timeout=300 --test_output=errors --noshow_progress \
  -- //... -//compiler:hcrt_lto_test
```

Result: **98 tests: 96 passed, 0 failed, 2 skipped**, build exit 0.
`air_rewrite_inspector_test` needs the longer `--test_timeout=300`; it passes
in ~57 s on an idle host.

## Benchmark baseline

Built with `/tmp/opencode/aircmake/aircc -O2` on x86-64 SysV, sequential,
`nice -n 10`. Instruction counts are `objdump -d | grep -c '^ *[0-9a-f]*:'`.

| Workload | Command shape | Time | Object bytes | Instructions |
| --- | --- | ---: | ---: | ---: |
| SQLite amalgamation | `-Isrc/sqlite -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -c src/sqlite/sqlite3.c` | 1.52 s | 1,681,096 | 284,267 |
| Lua core | compile every `src/lua/*.c` except `ltests`/`onelua`, `-DLUA_USE_LINUX` | 1.00 s | 570,104 | 80,402 |
| TCC | `-DONE_SOURCE=1 -DTCC_TARGET_X86_64 -Isrc/tcc -c src/tcc/tcc.c` | 0.48 s | 654,824 | 89,643 |

Monty harness: not built. It links its vendored AIR, not this worktree, so it
would not measure this tree.
