# Native resident phi-edge transfers

`--air-cross-edge-transfers` is a native SysV x64 AOT feature,
enabled by default only in explicit `-O3-aggressive` / `--air-tier3`.
Ordinary `-O2` and `-O3` keep it off unless explicitly requested. It does
not activate the parent AirCross trial. For example:

```sh
aircc -O2 --air-cross-ssa --air-cross-alloc \
  --air-cross-edge-transfers -c source.c
```

`--no-air-cross-edge-transfers` cancels the request. The feature uses
the reserved `AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS` ID in the existing
`AirFeatures` registry; rebuild all consumers after registry changes.
No wire-format or public AirValue operand semantics change.

It keeps the colored AirCross phi inputs in native-private parallel
register transfer records instead of recreating two scalar VGET/VSET
records per eligible logical transfer. The whole edge must contain only
remote, same-view, fully resident scalar integer/BOOL inputs with exact
source/destination home assignments and distinct destinations. Mixed
local/spilled/PRE/literal/vector/FP edges retain the old adapter. SIMD,
loop-loan trials, PGO, opaque assembly, custom/debug/unwind/label/layout
contexts and JIT entry are not part of this experiment.

The assigned register plan carries the exact predecessor-exit and
successor-entry masks. Preserve the former, not merely the latter:
without explicit VGETs, ordinary hole allocation would otherwise observe
the live source as free before the assignment. The initial prototype
conservatively reserves the union. Whole-block frame/var borrowers and
local/global temporaries use the same interference index. After allocation,
a mandatory independent plan verifier checks the actual physical homes,
unconditional transfer block and successor, masks, and simultaneous move
sequence (including cycles using the reserved scratch). Branch/switch
split blocks keep their identity even with empty ordinary value intervals;
the native switch compact planner may not thread through a protected
transfer block. Transfers are emitted before the final terminator offset,
so fixups include the real bytes. Only the native-private assigned trial
consumes the omitted copies; the portable IR verifier, VM and wire remain
block-local. A failed trial reconstructs the exact original allocated
adapter from the scheduled function before attempting its existing
fallback.

With the existing `AIR_CROSS_SSA_TRACE=1` diagnostics, a committed
`cross-edge-transfer x64` line reports edges, logical moves, eliminated
compatibility records, actual MOV instructions including cycle saves,
cycles, physical no-ops and split blocks. `cross-edge-rollback x64`
reports an abandoned trial followed by the old allocated path. Diagnostic
counts are not dynamic execution counts. The old allocator already
resolves some home moves, so eliminating two compatibility records does
not imply eliminating two machine instructions or speeding up execution.
