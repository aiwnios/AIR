# x64 allocator speed: options

Status: design. No code in this increment.

## Profile

`perf record` on `aircc -O2 -c sqlite3.c` (2K cycles:u samples, ~2.0e9 cycles)
puts the x64 backend far below the frontend and scheduler:

| symbol | share |
|---|---:|
| air_schedule_with_target | 7.3% |
| fe_lex_source | 4.0% |
| cir_verify | 2.5% |
| air_codegen_x64_sysv (allocator + emitter) | 2.3% |
| air_valid | 2.2% |
| aegraph_optimize_region | 2.1% |
| air_optimize_target_scratch | 1.9% |

The allocator is part of the 2.3% codegen entry (inlined
`x64_allocate_with_args`, include/air/x64_layout.h). Even a 2x allocator
speedup is worth about 1% of compile time, so this is a latency-polish task,
not a throughput rewrite.

Hot structure inside the allocator, by inspection of the loop bodies:

1. Per-block linear scan (`x64_allocate_with_args`, the `for k` / `for i`
   loop): scalar switch over value opcode, 16-entry `g_until[]`/`x_until[]`
   arrays, register-pool scans.
2. Precomputed clobber sweep for blocks >= 32 values: reverse walk with
   `next_write_gpr[16]`, `next_write_xmm[16]`, `call_at/div_at/shift_at`.
3. Address planning before the scan: `x64_plan_scaled_addresses`,
   `x64_plan_masked_branches`, `x64_frame_weights` fixed point.

## Options

### (a) Handwritten SIMD intrinsics (SSE2/AVX2 via air_cpu_features)

Vectorizable kernels are exactly the 16-lane masks: `g_until`/`x_until`
updates, `next_write_*` sweeps, pinned/incoming masks, and the parallel-move
busy sets. An AVX2 register could hold two blocks' 16-lane masks at once.

Estimated ceiling: the mask kernels are maybe half of allocator cycles, so
best case 2x allocator = ~1% compile time. Cost: target-specific intrinsics,
fallback paths, new tests for equivalence. Quality must stay byte-identical.

Verdict: only after (c) and only if a fresh profile shows the mask loops
dominating the allocator.

### (b) Portable SIMD / data-parallel DSL (Halide/ISPC style)

Halide is C++/LLVM-heavy and ISPC adds a separate compiler to the build.
The allocator's stages are a serial scan with data-dependent register
liveness, not a clean stencil; expressing them in a DSL would add a build
dependency and a second semantics to audit for a <=1% ceiling.

Estimated ceiling: same ~1%, with a much larger integration and
maintenance cost. Verdict: reject.

### (c) Scalar hyperoptimization (SoA layout, fewer passes)

Cheapest and lowest risk:

- Replace per-block `int g_until[16]` scans with a `uint32_t` busy mask plus
  `ctz` when looking for a free register.
- Fuse the precomputed clobber sweep with the address-planning walk so each
  value is touched once instead of two or three times.
- Precompute per-value facts (`air_arity`, float-ness, opcode class) into
  SoA byte arrays once per function instead of re-deriving them in the scan.
- Precompute loop weights once (already done) and avoid rebuilding the
  candidate pools per block.
- Skip the reverse sweep for short blocks (already at 32 values; measure the
  threshold).

Estimated win: 5-15% of allocator time, i.e. a few tenths of a percent of
compile time, with byte-identical objects checkable by SHA on SQLite, Lua
and the ctest suite.

Verdict: do this first.

## Recommendation

Implement (c) in small measured steps, keeping SQLite/Lua object SHAs
identical and reporting allocator cycles from a focused harness. Re-profile
afterwards; only pursue (a) if the mask loops are then the top allocator
cost. Do not take (b).
