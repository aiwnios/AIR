# e2k software linkage experiments

Run these commands from the AIR root. The assembly kernels isolate the
return dependency. The JIT test exercises the actual allocator, emitter
and native gateway. They answer different questions. Neither replaces an
application benchmark. All guest transfers use ordinary jumps; only C
entry and exit and explicit native imports use the native call mechanism.

## Return-chain microbenchmark

On v5 hardware, choose an allowed, otherwise idle CPU:

```sh
cd tools/e2k_retbench
lcc -std=gnu11 -O2 -march=elbrus-v5 -DAIR_E2K_RET_QP returns.c returns.S -o returns
./returns
taskset -c "$CPU" ./returns --measure > returns.csv
cd ../..
```

Omit `-DAIR_E2K_RET_QP` and select the target ISA to skip the two v5 QP
cases on an older chip. Use QEMU for **correctness only**, never for cycle
measurements. The default run checks the result hash, final depth, stack
and frame pointers, modified stack range and canaries. At depth *d*,
two alternating call sites descend *d* times and unwind from one leaf.
Each site contributes a distinct hash term. The hardware window stays
fixed throughout each chain. Indirect targets are page-aligned or in the
first part of a page (#146897); intersecting stores and loads have a
real intervening packet, not only a header delay (#123567).

`--measure` warms each case and measures nine paired slopes:
`(CLKR(2048 chains) - CLKR(1024 chains))/1024`. The two reads bracket
the assembly loop. CLKR is not serializing; the last result is consumed
and separated from the final read. Reject a nonpositive slope after one
retry. Low, median and high are sorted samples 2, 5 and 8. Link bytes count
logical reads plus writes, **not** cache-line traffic or hardware spills.

### E8C2 revision 3, 1.5 GHz, LCC 1.29.16

All 20 variants passed 768 checks. The table shows cycles **per chain**,
the midpoint of two independent run medians on CPU 31, rounded to the
nearest cycle. The largest relative difference between those medians was
1.35% (`qp2`, depth 64). An earlier run of the 11 common variants agreed
to within 0.07 cycles through depth 32. Concurrent work on other cores
was not controlled. Do not extrapolate these curves to a whole program.

| Variant | 0 | 1 | 2 | 4 | 8 | 16 | 32 | 64 | 128 |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| frame | 33 | 52 | 71 | 109 | 185 | 337 | 641 | 1254 | 2471 |
| frame-ct | 24 | 43 | 62 | 100 | 176 | 328 | 632 | 1246 | 2463 |
| link | 33 | 52 | 71 | 109 | 185 | 337 | 641 | 1254 | 2475 |
| reg4 | 33 | 49 | 65 | 97 | n/a | n/a | n/a | n/a | n/a |
| cache4 | 33 | 53 | 73 | 113 | 193 | 353 | 673 | 1323 | 2599 |
| pipe4 | 33 | 53 | 73 | 113 | 193 | 353 | 673 | 1323 | 2595 |
| qp2 | 33 | 53 | 73 | 121 | 217 | 409 | 793 | 1561 | 3103 |
| delay-ct | 24 | 40 | 56 | 88 | 152 | 280 | 536 | 1053 | 2078 |
| bypass | 33 | 49 | 65 | 97 | 161 | 289 | 545 | 1057 | 2090 |
| bypass-ct | 24 | 40 | 56 | 88 | 152 | 280 | 536 | 1048 | 2077 |

* `frame` stores both caller FP and return PC. Dropping FP (`link`)
  halved the bytes without shortening the critical path at modest depths.
* `reg2/4` require a **proven** bound of two/four levels. There is no
  overflow path. `cache2/4` add explicit shifts and conditional overflow;
  `pipe2/4` prepare the refill predicate early. Neither recovered the
  fixed-depth speedup, even in shallow cases with no actual spills.
* `qp2` packs two links into a single v5 QP register with `qppackdl` and
  `qpswitchd`. Its low 64 bits overlap a scalar GPR. Both halves must be
  initialized, with `nfx=0` throughout their lifetime. The separate
  `%qrN` spelling denotes two adjacent scalar lanes, not extra capacity.
  The packed variant lost another four cycles per level past two.
* `delay` stores the previous link unconditionally, changing the stack
  layout. `bypass` keeps a readable FP/PC pair at every level and mirrors
  only the top pair in two GPRs. The next `movtd` can start **before**
  refilling those GPRs. This removes about three cycles per level through
  depth 32 with no reduction in link bytes.
* `-ct` prepares CTPR3 in the caller and uses it only at the leaf. It
  saves about nine cycles **once per chain**, not per edge. A native call
  invalidates this shortcut. See [leaf.c](leaf.c) for the separate
  certified straight-line leaf experiment; a public or mutable target
  cannot use that private entry merely because its current body is a leaf.

## Pressure model

```sh
cc -std=c11 -O2 -Iinclude tools/e2k_retbench/pressure.c src/e2k_alloc.c -o pressure
./pressure > pressure.csv
```

For each of 4,284 rows the test runs the actual liveness analysis and
allocator. It models eight bytes per explicit spill/reload plus sixteen
per saved-and-restored GPR. It excludes link bytes, padding and gateway
work. With limit 100 (first 16 reserved), one call and two post-call uses
per value, reserving two additional lanes cost zero extra bytes at 80
live values and 16 bytes at 84. Four uses raised the latter to 48 bytes.
There is no general break-even depth: a mirror trades the return latency
against **that specific function's** additional pressure and boundary
work. Verify it in generated code.

## Generated calls, FFI and high pressure

The experimental `AIR_E2K_LINK_BYPASS` switch defaults to **off**. Build
both configurations from scratch. Consistent flags are mandatory for the
gateway assembly, bridge, emitter, thunk and test. In particular, do not
reuse a generated image between configurations.

```bash
for m in 0 1; do
  lcc -std=gnu11 -O2 -march=elbrus-v5 -DAIR_E2K_LINK_BYPASS=$m \
    -DAIR_ENABLE_E2K_BACKEND=1 -Iinclude -Isrc \
    tools/e2k_retbench/{jit.c,ticks.S} \
    src/{air,risc,x64_sysv,x64_win64,wasm,e2k,e2k_encode,e2k_sched,e2k_alloc,e2k_bridge,e2k_thunk}.c \
    src/e2k_gateway.S -lm -pthread -o jit-$m || exit
  ./jit-$m || exit
done
for n in 1 2; do
  order="0 1"; if [ "$n" = 2 ]; then order="1 0"; fi
  for m in $order; do
    taskset -c "$CPU" ./jit-$m --measure > jit-$m-$n.csv || exit
  done
done
python3 tools/e2k_retbench/compare.py jit-0-1.csv jit-1-1.csv jit-0-2.csv jit-1-2.csv
```

The generated driver repeatedly calls a recursive guest function with
0, 4, 16, 80, 82, 84 or 120 live values and 0, 1, 4, 16 or 32 nested
calls. Every live value is consumed twice after its recursive call.
At the bottom a generated leaf or a native thunk computes the same XOR.
Each configuration checks 140 executions against a C oracle, including
an aligned but deliberately unreadable entry FP, a null FP, canaries,
native callback counts and the complete guest backtrace at native entry.
Code is written before the mapping is changed to read/execute.

Only the generated loop and the fixed gateway transition are timed.
As above, use nine paired slopes; the short batch is 256 chains below 64
live values and 64 otherwise. Host reference computation and stack walks
are outside the measurement. Static counters in each CSV row describe
the recursive **function**, including both branches, not dynamic events.
The comparison script validates matching `ffi,live,depth` rows and static
counts within each build. It reports percentage changes in the median
cycle count and the range of paired changes. Negative means faster.

When pressure allows, the guarded emitter uses r24/r25 for the return PC
and caller FP, keeping r16..23 available for the gateway. Dense allocator
indices for the memcpy scratch run skip the pair at encoding time. A
mirrored non-leaf publishes the ordinary two-word frame before
changing FP. Its return starts `movtd` from the mirror, then refills
from the caller's frame. If returning to the native leave label, the
refill first selects the current entry's sentinel; it must not dereference
a null or external profiling FP. Native calls are free to overwrite the
pair. After a native return or a restored continuation, predicate 31
requests a refill from the current canonical frame. Fresh tasks instead
start at a function entry. No extra task-pad or hardware-stack state is
needed. The generated benchmark does **not** apply the separate caller-
prepared CTPR3 shortcut from the assembly `-ct` variants.

### Measured JIT tradeoff before pressure gating

At AIR `4b552548` both builds passed all 140 checks on E8C2 hardware. We pinned CPU 31
and reversed the run order for the second pair. Of 70 matching rows,
41 improved in both runs, 21 regressed, seven tied (native leaf, depth
zero) and one reversed sign (120 live, depth 32, generated leaf).
For depths above zero with 0, 4 or 16 live values, all 24 cases improved.
The median of the 12 per-row cycle deltas for a generated leaf was
−4.35%; with a native leaf it was −2.55%. These are unweighted synthetic
cases, **not an application speedup**.

Cycles per chain at depth 16, midpoint of the two run medians. Static
counts are for the recursive function alone. The extra loads from the
mirror include predicated reloads which need not execute.

| Live | Generated leaf | Native leaf | SSA spill stores | Saved GPRs | Code bytes |
|--:|--:|--:|--:|--:|--:|
| 0 | 821 → 753 | 852 → 788 | 0 → 0 | 0 → 0 | 448 → 544 |
| 4 | 837 → 801 | 868 → 836 | 0 → 0 | 4 → 4 | 592 → 696 |
| 16 | 1237 → 1217 | 1268 → 1252 | 0 → 0 | 16 → 16 | 1040 → 1144 |
| 80 | 3893 → 3873 | 3924 → 3908 | 0 → 0 | 80 → 80 | 3464 → 3560 |
| 82 | 3973 → 4017 | 4004 → 4052 | 0 → 2 | 82 → 80 | 3536 → 3712 |
| 84 | 4133 → 4257 | 4164 → 4292 | 2 → 4 | 82 → 80 | 3664 → 3800 |
| 120 | 8165 → 8289 | 8196 → 8154 | 38 → 40 | 82 → 80 | 5448 → 5560 |

At zero live values the generated case saved four cycles on each
additional level through depth 32 (1557 → 1425 there). A native leaf
removed the four-cycle fixed benefit at depth zero (116 → 116), but
not the per-level benefit (1588 → 1460 at depth 32). At 80 live values
savings fell below 1.6%. At 82, two additional spill stores and four
extra reloads replaced two register saves and restores. Seven of the
eight nonzero-depth rows regressed. The largest slowdown was 3.12%
(84 live, depth 32, native leaf, 8212 → 8468). The crossover reflects
these particular live sets, not a threshold on source variable count.

### Adaptive run

The pressure gate runs the allocator once at the original 100-lane
limit. Dense indices 98/99 encode as r24/r25, so those two GPRs are
allocated last. When high-water exceeds 98 the function uses ordinary
software links and sets predicate 31 on return, even if it is a leaf.
A low-pressure caller then reloads its own mirror. This is a per-function
decision from final liveness and frame planning, not a hard-coded count
of call arguments. It adds no guest-side pressure test.

Two further paired runs on the same E8C2 retained all 32 nonzero-depth
wins through 80 live values. All 20 matched rows at 82 and 84 live tied
the default medians exactly in both runs. At 120 live, seven of ten also
tied. The deeper outliers varied between runs (native leaf, depth 32:
+2.97% and +0.005%), so no high-pressure speedup is inferred. For all
three high-pressure kernels the emitted byte and packet counts, spill
traffic and caller saves matched default. Two extra predicate operations
fit existing packets, one per return site. Code growth in the smaller
kernels remains; keep the switch opt-in until real workloads justify it.

### Why keep the FP mirror?

A separate E8C2 experiment kept only PC in r24 and loaded the enclosing
FP from the current frame in parallel with `movtd`. That freed one GPR
and removed one predicated reload per continuation. At 0, 4, 16 and 80
live values the recursive test function shrank by 16, 8, 8 and 8 bytes,
respectively. The packet count stayed the same.

Against the adaptive pair, 57 of the 70 cases tied exactly in both runs
with the run order reversed. All ten 80-live cases took **one additional
cycle per chain**, independent of depth, in both runs. The other three
midpoint changes were at most 0.30%, within run-to-run variation. There
was no clear latency advantage to offset that extra dependency, so the
PC-only variant remains an experiment, not a third build mode.
