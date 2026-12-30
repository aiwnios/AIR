# Combined demanded-bit and zero-mask bitfield gate

Local research candidate `897492e3f5b048806bd40b378309e4145e58d997`
vs `fad2574321c41254188608b690b3b3a0322e3d72`. Both features are opt-in;
this is not a default policy change. The two source changes are demanded-bit
v3 and omission of zero-mask ordinary C bitfield write bytes. The separately
measured byte-coalescing V4 and range-pruning prototypes are **not** included.

## Correctness

- Exact frozen code built using `self_host_gate.py --rev 897492e3... -j2
  --timeout 1800 --cflag=-O3`, with both `AIR_EXPERIMENT_DEMANDED_BITS=1`
  and `AIR_C23_EXPERIMENT_BITFIELD_ZERO_MASK=1` exported. Stage1, stage2,
  stage3 each verified 56 compiler translation units; all 59 stage2/3
  digests identical, nine stage smoke groups passed. Stage3 compiler SHA256
  `742cbe2d379f0b03a8b997f95118733ecd085b639a513e6ec778c0343f37702c`.
- `project_smoke.py` on that exact stage3, same flags enabled: kissfft, Lua,
  LZ4, minimp3, QOI, SQLite, stb, xxHash, zlib, cJSON, TinyCC upstream make
  test all pass (11/11).
- Static CTest: 580 passed, 3 skipped, one failed on the original
  `air_c23_x64_icache_entry` fixture. Isolated flags: OFF/OFF and OFF/ON
  pass, ON/OFF and ON/ON fail the 8-vs-16-byte positive padding difference
  assertion. Demanded bits shifts code layout; the old walk fixture
  legitimately stops admitting a 16-byte padding candidate. A diagnostic
  run of the original fixture (not a replacement regression test) confirmed
  linked phase/reference execution checks pass, with 0/0/0/1/1 admitted
  headers for alignment 1/8/16/32/64 and 3 observed linked padding sites.
- Test-only commit `007d8ddd99ff84f1929a5bec94f2f76b7e67bae3` changes
  `x += 7` to `x += 128` in that fixture, preserving every assertion.
  The full test now passes all four flag combinations with both frozen
  stage0 and strict stage3 (8/8). For each combination the test reports
  0/0/1/1/1 admitted headers and seven linked padding sites; all linked
  reference executions pass. No compiler code changed after the exact
  self-host/project gate; 581/584 passed across the full run plus the
  corrected-test rerun, not a second full CTest run.

Raw receipts: `air-bench/runs/combined-small-pass-fad25743`:
`selfhost/report.json` SHA256 `faaa281c02829be41dc40387a9c038326714ceb60b3c1b48338215bbe3ef24b1`,
`projects/report.json` `62b2fd9390c1a0760dec2b907bbd80ff9a4152274161b4bb14c4eb98fed01b95`,
`ctest.log` `c5e4d661931f0c86ca0e1ed9c65db3d3b787608f9228fd906033c1ebf4023200`,
`icache-fixture-recheck.log` `8d2c23ab274fcf287c2a2c668e706494792afcf5196bb5e3e17ea362d8cf308b`.

## Compiler text and throughput

The exact strict stage3 candidate `.text` is 13,924,675 B vs
13,938,323 B for the earlier strict stage3 baseline, a 13,648 B reduction
(-0.098%). Baseline source at `fe312876` differs from `fad25743` only in
workflow and documentation files; baseline compiler SHA256
`63a67d0abb0e9f08b9cc277ac76a95e6b6233c8f89f4041a191f62178289325e`.

Paired local compiler throughput: 8 real TUs (SQLite amalgamation, Lua
lstrlib/lvm, zlib deflate, xxHash, LZ4, QOI, minimp3), pinned sources and
same flags/headers, O2/O3, three rotated rounds per tier, four arms: A=stock,
AA=same stock, B=candidate both ON, C=candidate both OFF. CPU6 pinned,
CPU7 sibling busy <=8.34% in all 192 measurements; all six rounds accepted,
PMU events 100% scheduled. Every A/AA/C object byte-identical per TU/tier;
B deterministic, 8/8 objects changed at each tier. Median of per-round
summed deltas vs A (%):

| Tier | Metric | A/A | B both ON | C both OFF |
|---|---|---:|---:|---:|
| O2 | CPU | -0.168 | +0.025 | -0.216 |
| O2 | wall | -0.169 | +0.029 | -0.220 |
| O2 | compiler instructions | -0.002 | +0.095 | -0.139 |
| O2 | compiler cycles | -0.192 | +0.161 | -0.249 |
| O3 | CPU | +0.145 | +0.195 | +0.474 |
| O3 | wall | +0.144 | +0.072 | +0.525 |
| O3 | compiler instructions | +0.002 | +0.085 | -0.136 |
| O3 | compiler cycles | +0.098 | +0.213 | +0.456 |

Both-enabled compile cost is effectively neutral on this limited sample.
This does not establish a combined runtime speedup, and no arithmetic
addition of the individual codegen wins is justified. Keep both switches
off by default pending a release decision. Raw script/log/JSON SHA256:
`compile-paired.py` `3abebab8ff4c6c049c63ddea58a6153dc58ec3635066c74c143f90776eb86a76`,
`compile-paired.log` `65dab804d0ee887f8586443fd03e28e23ecdca356acc1dd7c60c8fea2640c70f`,
`compile-paired.json` `37f549a99c4b4e79fab8c48b259e27661bb68920f0d5c3e0801e3d9b652290eb`.
