# Experimental Elbrus AOT scalar SSA

`AIR_EXPERIMENTAL_E2K_SSA=ON` builds an experimental capability. AIR
still requires an explicit `AirFunction.e2k_ssa_flags` from its AOT caller
and ignores it in JIT mode. The AOT flag selects only the narrow frame
pass. It does not assert safety or change the default ABI.

## Addressable locals: first arm

The pass selects up to eight distinct aligned integer/F64 words from a
bounded AOT leaf (up to 64 blocks and 1024 values). Any address exposure,
opaque access/call, unknown CFG, overlap or mixed carrier rejects that
candidate. Bytes in incoming homes are not promoted. This first arm
requires all memory operations to be direct frame accesses: removing a
private store must not relax the order of faulting external memory.

On the closed CFG, must-definition starts at the function entry with no
defined frame words and proves that every reachable upward-exposed
read has a full store on every path. Backward liveness prunes overwritten
stores. At joins, existing `AirVar` homes represent the value selected by
the predecessor; the leaf allocator can give them registers. No extra
blocks or source labels, no speculative accessibility, no FP arithmetic
reassociation, and no new guest ABI state. There is one ordinary optimizer
and code-generation pass. Only a selected shape copies the input.

## Physical scalar promotion pilot

E8C2 model 9 rev 3, CPU 31 pinned, LCC 1.29.16. [Raw AB and BA CSV](e2k-ssa-r1.csv).
Each row uses medians of nine batches: compilation includes constructing
the AIR fixture, optimizing, emitting and disposing the result. Execution
uses CLKR and includes a gateway entry per invocation. The loop performs
64 iterations. The joins are too small to separate from gateway and
measurement overhead.

| Fixture | AB compile, µs | BA compile, µs | AB ticks | BA ticks | Text bytes |
|---|---:|---:|---:|---:|---:|
| Integer join | 37.761 → 33.515 | 38.203 → 33.607 | 278.014 → 278.014 | 278.014 → 274.014 | 176 → 120 |
| Loop | 72.624 → 56.800 | 73.092 → 56.792 | 1636.014 → 1235.014 | 1636.014 → 1231.029 | 296 → 184 |
| F64 payload join | 36.392 → 32.378 | 36.745 → 32.350 | 278.014 → 278.015 | 278.014 → 274.014 | 160 → 104 |

The loop used 20 → 13 packets, its 48 bytes of frame and 5 loads/5
stores disappeared, and its window grew 20 → 22 GPR with no spills.
The approximately 25% loop tick reduction is a microbenchmark, not a
GUI result. Do not infer native throughput or compile latency from QEMU.

## Verify

`test_e2k_ssa` exercises actual AIR-to-E2K generation and can run either
as a structural host test or through the real compiled guest gateway.
It checks page-sensitive branches, an integer branch join and loop,
raw F64 payloads, and byte-identical fallbacks for escaping, partial,
uninitialized, mixed or external memory and for JIT. Native-only timing can use:

```sh
taskset -c 31 ./test_e2k_ssa
taskset -c 31 ./test_e2k_ssa --measure 0
taskset -c 31 ./test_e2k_ssa --measure 1
# Repeat in reverse order.
```
