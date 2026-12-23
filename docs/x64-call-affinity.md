# Outgoing scalar argument affinity (experimental)

Enable with `--air-call-affinity`; `--no-air-call-affinity` is the default.
The C driver forwards this switch to the native x86-64 frontend. Library
consumers can set `AIR_X64_OPT_CALL_AFFINITY` on an individual function.
This changes **register choice**, not the ABI, CFG, instruction scheduler,
interference edges, spill policy or the set of calls eligible for parallel
moves.

For each SSA value, its half-open last-use index identifies at most one
outgoing call. Inspect the call's bounded argument list and verify the value's
identity and integer argument position. Ignore target-only uses, live-through
values, variadics, aggregate arguments/returns, sibling tails, TLS, Microsoft
and custom ABI profiles. The remaining call's parallel mover already skips
identity moves. A repeated argument prefers the first position, so it can
skip one move. The existing parallel mover still handles cycles and duplicate
sources.

The scan first tries its existing stable-home/two-address choices, then
prefers the suggested register among already-free, unclobbered registers.
Graph coloring unions the hints on contracted nodes and consults them after
existing copy/entry preferences, intersected with both the register palette
and the complement of interfering and forbidden colors. A hint is never a
precolor. Named homes remain reserved; this optimization does not eliminate
loads from named homes across CFG edges.

## Evidence on Linux/x86-64

AIR 0e52005eccbe7b13ee67a35c8c7e48c2740d5772, Lua
1ab3208a1fceb12fca8f24ba57d6e13c5bff15e3, C23 driver at `-O3 -march=native
-DLUA_USE_LINUX -std=gnu11`. Each number below is for the `luaV_execute`
symbol, measured by objdump/nm. Stack references include address formation
and do not count dynamic spills. The rows are separate comparisons.

| Allocator used by the dispatcher | Bytes off → on | Instructions off → on | Explicit stack references off → on |
|---|---:|---:|---:|
| Pin alone, ordinary computed goto (scan) | 38949 → 38909 | 8921 → 8909 | 1776 → 1776 |
| Pin alone, switch control (graph) | 32296 → 31889 | 6247 → 6123 | 2354 → 2350 |
| Separate #3603 graph-eligibility patch, ordinary computed goto (graph) | 36495 → 36152 | 8127 → 8010 | 1762 → 1762 |

On the third row, 64-bit register-to-register moves fell from 881 to 766;
argument-register moves in the uninterrupted run directly preceding a call
fell from 300 to 215. All other Lua translation units were held fixed (stock
objects). The 10-iteration table-sort benchmark produced 37354777 for each
build. On a Ryzen 7 7745HX, pinned CPU 12, six rotating A/A/B triples
measured a −0.48% median paired CPU-time delta vs eligibility without affinity
(A/A −1.52% to +1.76%), −0.46% user cycles and −0.29% user instructions.
Nine compile triples measured +0.28% lvm.c compile wall time (A/A −2.50% to
+0.81%). This is not a demonstrated runtime speedup: keep the switch opt-in.

`air_c23_call_affinity` compares 4096 output lines from separate C translation
units to the native host compiler in both allocator modes; it requires changed
object bytes with the experiment enabled and identical default/explicit-off
objects. Cases cover multiple destinations, a repeated argument, direct and
indirect calls, call results, live-through values, variable shifts/division
and overflow to the stack. The existing graph unit and C differential tests
also pass. Fourteen soft/portable upstream Lua scripts passed with and without
affinity on the #3603 build; this is not a full Lua or compiler suite.
