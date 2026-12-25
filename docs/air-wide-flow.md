# Sparse AIR control flow

Set `AIR_WIDE_FLOW=1` to allow the experimental paths in existing pass
selectors. An unset variable or any other value leaves them disabled.
The ordinary small CFG still uses its 64-bit sets. No public IR layout,
serialized ID, calling convention or profile format changes.

## Working with the graph

Start with `AirFlow g = {0}` and call `air_flow_free(&g)` on every exit.
`air_flow_build` builds both directions in compressed sparse row order,
indexes values by owning block and marks reachable blocks. Successors of
block k occupy `to[off[k]..off[k+1])`. Predecessors use `from` and `roff`.
Duplicate targets are retained. The graph uses 32-bit block, value and
slot IDs. Zero is a valid ID in all three domains. Missing block links
use `AIR_FLOW_NONE`, and the writer index stores one-based value IDs.

`air_flow_index` adds iterative Lengauer–Tarjan dominators, child lists,
dominance intervals, SCC membership and single-entry loop candidates.
`air_flow_loop` collects nested natural loops on demand. Share a work
budget across queries and consume members before reusing the queue.
The graph and scratch storage scale with blocks, values and actual edges.
No per-block dominance or loop-membership matrix is built. The graph
rejects more than 1,048,576 edges. A pass can decline an optimization
on allocation failure or when it exhausts its work budget.

Use `air_flow_prepare` for direct, validated optimization inputs.
GVN and PRE share the index through value-only replacements. Discard it
after changing terminators, block order, slot numbering or value positions.
The ordinary builder has no way to infer legal computed-goto destinations.
Only callers with the existing SSA target proof supply indirect targets.
In wide mode multiple destinations share one synthetic block at ID
`f->nb`. It has no AIR values and never becomes a real block or PGO entry.

## Pass scope

* GVN reuses an existing slot only within its defining dominance scope.
  Cyclic writers are excluded even in irreducible components. Calls and
  loads receive opaque value numbers.
* SCCP retains its existing tier and Wasm selector (`AIWN_SCCP`) and the
  separate native indirect selector. The wide solver joins executable
  writes by slot. It can miss folds after overwrites. Reads need a
  dominating definition or a bounded all-path initialization proof.
  Switches keep all arms. Rewrites wait for convergence.
* Wide LICM hoists pure integer expressions using once-written slots
  into the unique outside predecessor of a single-entry cyclic SCC.
  It does not speculate loads or division. Nested loops can be queried
  separately but the transform currently uses the outer SCC.
* Native PRE remains a single two-predecessor insertion. It requires
  immutable operands and single-successor incoming blocks. Insertions
  remap call operands, argument records and dynamic variadic counts.
* Wide MemorySSA uses one link per value and one exit definition per
  block. It retains the private-frame and clean exact root requirements,
  call clobbers and a shared 16-step query budget. Difficult merges and
  cycles can therefore suppress forwarding.
* Both MemorySSA sizes and compact frame load elimination reject numeric
  forwarding of tagged table symbols. Their immediate fields are relocation
  placeholders. A SysV call clobbers the padded frame home at its return
  offset even when the callee is read-only. The caller spills the returned
  registers there. A proven disjoint slot remains eligible.

## Validation

Build identical Release configurations with `AIR_BUILD_C23=ON` for the
baseline and candidate. Build `test_air_flow` with `AIR_BUILD_TESTS=ON`.
The test covers 65,536 blocks, values and slots, a deep cycle, a long
memory chain, closed and rejected jumps, nested loop budgets, ABI remapping,
1,000 random graph oracles, 500 scalar interpreter comparisons and
250 random forward graphs with switch arms evaluated on eight inputs.

The regression cases run the two-block compact and 65-block wide paths
both in isolation and through the load-elimination pipeline. On Linux
x86-64 they also execute generated code calling a C function that returns
a mixed integer and double aggregate in RAX and XMM0. They verify the
two frame lanes and check a disjoint slot. Cyclic tests cover a branch
that must be revisited after a backedge changes a slot, conflicting
memory definitions and a self-referencing memory phi.

Run the matched Linux x86-64 experiment with the prepared trees described
in [the project benchmark guide](../bench/projects/README.md).

```sh
python3 bench/projects/wide_flow.py --source-root "$SOURCES" \
  --baseline "$BASE/aircc" --candidate "$NEW/aircc" --cpu 4 > flow.csv
```

The runner rotates baseline, disabled and enabled order for three rounds.
All arms use GNU11, `-D_GNU_SOURCE`, `--air-dom-gvn`, `--air-simple-pre`
and `--air-licm`. Object compilation excludes linking. GNU size reports
the linked executable's text column. SQLite runs the project index case
with 800 iterations, Lua runs the project script with 10 iterations and
TinyCC compiles its own one-source translation unit. The runner compares
the complete ordered object hash list between main and disabled, then
checks stdout or TinyCC's generated object across all arms. Runtime is
the workload's internal timer for SQLite and Lua and wall time for the
TinyCC subprocess. Each build gets one warmup and three measured runs.
The AIRcc comparison exercises the selected native pipeline. It does
not isolate each pass or time tiered SCCP.

## Measurements against main at `b20bf345`

Source revisions were SQLite `f3d536d`, Lua `1ab3208` and TinyCC `3d75aa8`.
All 18 matched rounds passed the output and disabled object comparisons.
Columns show medians across the three builds in baseline / disabled / enabled order.

| Project | Level | Compile ms | Text bytes | Runtime ms |
|---|---|---:|---:|---:|
| SQLite | -O2 | 474.59 / 478.94 / 526.36 | 1,484,380 / 1,484,380 / 1,484,316 | 201.92 / 203.12 / 210.82 |
| SQLite | -O3 | 518.73 / 529.48 / 554.65 | 1,360,082 / 1,360,082 / 1,360,178 | 191.98 / 197.59 / 199.08 |
| Lua | -O2 | 352.29 / 327.39 / 367.32 | 305,676 / 305,676 / 305,692 | 536.00 / 504.41 / 481.83 |
| Lua | -O3 | 367.74 / 362.35 / 338.92 | 300,249 / 300,249 / 300,265 | 405.87 / 399.08 / 397.48 |
| TinyCC | -O2 | 178.36 / 183.56 / 187.50 | 643,411 / 643,411 / 643,299 | 35.02 / 35.58 / 35.61 |
| TinyCC | -O3 | 187.91 / 196.56 / 216.76 | 577,047 / 577,047 / 577,143 | 33.92 / 35.04 / 34.29 |

Keep wide selection opt-in. The largest absolute text change was 112
bytes. Relative to main, enabled median compile time rose by 10.9% for
SQLite O2 and 15.4% for TinyCC O3. Lua O2 ran 10.1% faster, while SQLite
O2 ran 4.4% slower. Timing differences between byte-identical builds
also show substantial noise. Three builds per arm do not establish a
general speedup. Object parity covers these workloads. The compact
correctness fixes intentionally change code for the affected witnesses
even with wide flow disabled.
