# Experimental C23 callback-inline register residency

This is a proof-scoped native x86-64 SysV experiment. The residency policy is
off by default and requires the separately enabled proven-callback inline
policy (`--air-inline-proven-callbacks`).

* `--air-c-inline-residency` admits a bounded set of fixed private scalar
  locals created within an admitted callback-inline lineage to the existing
  scoped mem2reg pass. It also recognizes independent closed per-block
  store/load epochs when every actual access block has a full write
  before its first read.
* `--no-air-c-inline-residency` explicitly disables residency.

The lowering retains private inline provenance in transient CIR metadata
attached to the function, using ordinary local IDs and a bounded list.
Nested inlines inherit callback provenance. Neither AIR function ABI,
Apter slab geometry, nor serialized CIR/AIR representation changes.
Optimization facts are available before vector planning; this is not a
VPlan reordering or a claim that vectorization occurs.

The existing address-taken, escaping, volatile, partial-access, exact type
and size, birth/must-definition, and call-live guards remain. A multi-block
closed epoch means there is no value transported across block boundaries:
each use is dominated in its own block by a complete private definition,
so repeated loop entries do not require a previously retained value.
Control-flow labels, observable physical frames, debug/async unwinding,
unknown or escaping addresses, and call-crossing local lifetimes are not
admitted by this extension. No arbitrary memory loads are promoted.

## Evidence (AIR ea44354a9407aa73645d28031f5aeb5dda8955c8 + prior proven-callback patch)

Pinned scalar xxHash e626a72bc2321cd320e953a0ccf1584cad60f363,
GCC 14.2.0 oracle, XXH_VECTOR=0, no SSE2/int128 source feature selection.
The following static wrapper code census includes instruction operands
based on rbp/rsp, including LEA; it is not dynamic memory traffic.

| Tier | mode | bytes | instructions | stack operands |
| --- | --- | ---: | ---: | ---: |
| O2 | callback off | 575 | 150 | 44 |
| O2 | callback only | 1071 | 248 | 86 |
| O2 | callback + residency | 878 | 210 | 64 |
| O2 | residency + global RA + home reuse | 730 | 192 | 45 |
| O3 | callback off | 509 | 137 | 29 |
| O3 | callback only | 928 | 230 | 65 |
| O3 | callback + residency | 731 | 192 | 46 |
| O3 | residency + global RA + home reuse | 730 | 192 | 45 |

The callback-off wrapper retains calls to hot helper functions, whereas
the callback-inline wrapper includes their bodies. Wrapper counts alone
do not establish whole-program improvement. Natural-loop census excluding
LEA shows callback-only to residency-only outer-loop memory reference
counts 42→24 (O2) and 29→14 (O3); the lane-loop counts are 6→2 at both
tiers. Three formerly frame-resident loop counters are admitted and a
separate scramble scalar has closed epochs. A cold partial-loop counter
with an overlapping call remains unpromoted.

An independent immutable-identity normalization experiment was not
carried into this patch: it had no measured wrapper density benefit.
No selected vector plan occurred on this scalar workload.
On Chopped Ryzen 7 7745HX CPU12, exact old-base ELF timings across
six balanced A/A/C groups per tier found hash interval -25.93% O2
and -37.95% O3 versus callback-off, user cycles -14.36%/-22.74%,
instructions -8.37%/-8.91%; A/A hash <0.52%. All 72 timed outputs
matched; same harness and checksum. The added global RA/home-reuse
variant was practically identical. These timings are evidence for the
old tested compiler pin only, not a claim for subsequent commits.

Tests: 26,160 paired XXH3-64/128 size/seed/alignment answers per mode
matched GCC; 510 object builds across 102 tier/TU combinations preserved
the original off/on objects, and only the two xxHash objects changed
from callback-only under the new modes. All 24 output checks from 20
project builds (Lua, SQLite scan/index, zlib, LZ4 and xxHash) matched.
Focused tests cover independent switches, explicit opt-outs, nested
callback ancestry, closed epochs, sibling read-before-write, call-live
locals, partial/escaping/volatile storage, and ambiguous callbacks.

The full old-pin native closure passed Chopped's strict traced self-host
gate with only callback+residency on and the identity pilot off:
58 translation units in each of 3 self-built generations, all 9 smoke
checks, stage2/stage3 byte-identical across 61 object/archive/ELF digests.
Cloud CTest had 399 passes, 37 optional skips, five host/tool failures
all independently rerun green on Chopped. These gates do not establish
the same outcomes on an untested later base.
