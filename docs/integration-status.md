# Integration status (paused for host load)

Branch: `integrate/compiler-subtree-1222` in `~/workspace/AIR` (never pushed).

## Stage SHAs

| Stage | SHA | Result |
| --- | --- | --- |
| Consolidate AIR-relevant compiler subtree (mapped layout) | `4c1818f` | CMake suite 228/228 |
| Replay `air-eff-patches-1222` | `d37de44` | CMake suite 228/228; 4 applied, 7 dropped as duplicates already present in 7588069f semantics |
| Import monorepo `compiler/` subtree at root with manifest | `e34f723` | Manifest: 1,586 source blobs, 1,568 exact matches, 18 excluded product/runtime files, 0 mismatches, 0 missing, 0 extra |

## Import manifest

`docs/compiler-import-manifest.md` and the per-file TSV
`docs/compiler-import-manifest.tsv`. The imported layout is `compiler/` at
the standalone AIR root. Excluded: HCRT runtime adapter/test/bench files and
the TempleOS product ABI harness/doc. HolyC frontend sources are retained
inside `compiler/holyc` because the imported compiler layout builds them;
no HCRT/TempleOS runtime glue is present.

## Final-gate status

- CMake: last full run after the import was **227/228** with
  `air_wasm64` failing. The earlier pre-import tree was 228/228. The failure
  must be reproduced and fixed on a responsive host before claiming green.
- Bazel: **not yet run** on the final import SHA. Root `BUILD.bazel` and
  `compiler/BUILD.bazel` both exist; the root workspace is the standalone
  build and the imported subtree brings its own package. The exact Bazel
  command and pass/fail/skip totals still need to be recorded.
- AIRcc: covered by the CMake C23 tests; a dedicated final receipt is still
  pending.

## Pause

Heavy work stopped on request while the host load is 20-29 on 16 CPUs.
No builds, test suites or profiling are running from this lane.
