# Combined native C23 compile-time hot paths

Base `0d182e3a8bc719050c435356e66d70856c37baae`; final tested code
`faa2b4177989e0897053e3395342c9318d9d9c05`, tree
`0f0208e94517714e29aa132a06b2d4f20a80105e`.

## Integrated changes

- `71813de3`: direct 16-byte SysV two-INTEGER results into a proven private
  final frame home. Keep full privacy proof, qualifier and escape gates;
  remove the initial 16-byte copy, not the later externally visible store.
- `9d0c153f`, `9bdf561b`: stream generated x64 machine bytes and five fixup
  kinds through the existing Assemblair ELF layout. Complex assembly and
  non-x64 still use text; no changes to `ar`, `ld`, `-S` or external AS.
- `c4e78cd4`: use typed CIR facts to skip unavailable uncommon lowerers.
- `6389917a`: avoid scoped-liveness fixed points for rejected homes and
  backward call-liveness when it has no consumer.
- `faa2b417`: reconcile the result-home admission predicate with direct
  register-pair returns. Initial combined 6389917a passed 573 CTests with
  3 skips and 1 failure: the pair ABI runtime oracle passed at the tested
  tier, but the original expected two `movdqu` copy removal was absent.
  The CIR fast path admitted only memory returns. The new shared
  `pair_result_call` predicate admits eligible INTEGER pairs while keeping
  the proof and unchanged regression test intact.

## Final correctness gate

Fresh 599-target Release build, incremental rebuild for the narrow
admission fix, unchanged full suite: 574 passed, 3 skipped, 0 failures
(577 tests, 302.08s wall). Strict native bootstrap at the exact final
revision: 56 verified source TUs at each of stages 1, 2 and 3, 59 stage2/3
artifact digests equal, and all 9 compiler checks passed. All 11 project
smoke gates passed with stage3 (kissfft, Lua, LZ4, minimp3, qoi, SQLite,
stb, xxHash, zlib, cJSON, TinyCC upstream `make test`); 61 native objects
were audited. No unvalidated normalization experiment included.

## Matched fixed-source compiler measurement

The producer compilers were separately bootstrapped at the two exact
source revisions. Both compile the same 56-TU official base source and
flags from the base's strict stage0 plan, with native object output. A and
AA use the same AIR-built stage3 compiler (SHA-256
`79c9ba09f9e251c33b1e8cecd02ddcf20afd2a9c97cda8a03b6d777ae23be754`);
B is the final AIR-built stage3 compiler (SHA-256
`6c4da46ee22fbd137dd54fed4ce61f133af6a74ac08154ab20722109112ef9a4`).
Three shuffled matched triplets, 504 compile commands and nine linked
outputs, with CPU12 affinity under the timing lock. CPU and wall are sums
of compiler subprocess times; RSS is each arm's maximum process high-water
mark. Archive/link commands are validated but excluded from timing.

| Metric | A/AA midpoint median | B median | Paired median change | A/A median absolute difference |
|---|---:|---:|---:|---:|
| CPU seconds | 39.008 | 37.734 | −3.27% | 0.157% |
| Wall seconds | 39.089 | 37.830 | −3.19% | 0.155% |
| Peak RSS KiB | 195186 | 159692 | −18.18% | 0.248% |

All three CPU and wall comparisons favor B. A/AA artifact hashes matched
for all 59 outputs and all A/AA/B hashes were stable across rounds. Across
A to B, 47 of 56 object digests matched; nine objects and the three linked
artifacts changed consistently with the combined optimization. The strict
final-source self-host stage2/3 equality is a separate correctness gate;
we do not claim identical generated code to the previous compiler. The
separate lane timing results are not additive. This is compilation cost,
not generated-program runtime. Full raw evidence is under
`~/workspace/air-bench/runs/compile-hotpaths-integrate-0d182e3a`, including
`first-gate`, `ctest.xml`, `bootstrap/report.json`, `projects/report.json`,
`bench/plain*/rows.jsonl`, `bench/plain*/{A,AA,B}/digests.json`, `replay.py`,
`summary.log` and the exact code revision/tree.
