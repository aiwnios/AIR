# Experimental x86-64 AIRcc optimization controls

Original validation base: e034da7749fbec23e3341b939ca6cbb5135f65f3.
Replayed onto c72dd6ac8fc2e7364c2b48a69093d607918ce0e1, retaining later
driver diagnostics, global-data pruning, block renumbering and the PGO
session counter bound.
Except for the selective native O3 block-provenance default, these
switches are independent and opt-in; a later negative spelling reverses a positive
one. Ordinary `-O3` retains the stock graph policy and its original
computed-goto fallback. Graph labels and named homes remain opt-in. This is native
C23 → CIR → AIR, not an LLVM path.

| Switch | Behavior |
|---|---|
| `--air-graph-labels` | Allow the already-selected graph allocator to handle GNU computed goto only if every fragment is a verified zero-byte block-entry ELF label. Does not select graph allocation on its own. |
| `--air-call-affinity` | Prefer an already legal outgoing scalar SysV argument register; does not force any color or coalesce edges. |
| `--air-var-home-reuse` | Allow disjoint named integer variables to share a callee-saved GPR when CFG liveness permits. Does not enable graph-label eligibility. |
| `--air-c-block-provenance` | Keep a known typed private scalar definition directly available within its block at O2/O3. O3 defaults to large dispatch functions and, with scoped mem2reg, private pointers confined to a return block. |
| `--air-c-inner-mem2reg` | Extend scoped promotion to qualifying, initialized private scalars declared after entry at O2/O3. All initialization, lifetime and CFG checks still apply. |
| `--air-fn-layout` | Order the translation unit's functions with HFSort+ over the call graph, sink cold functions into `.text.unlikely` and align hot entries. Independent of `--air-icache-layout`; see [function-layout.md](function-layout.md). |

The labels' existing immediate is not an x86 instruction operand. The
x64 emitter recognizes the ELF-label descriptor, records the position and
emits zero bytes without reading the immediate. CIR lowering now sets the
immediate to one of three below, only for the corresponding experiment.
No new AirFunction field, instruction, enum opcode, flag bit or serialized
format is required.

| Label option | Named homes | Zero-byte label immediate | Graph eligibility | Named-home CFG attestation |
|---|---|---|---|---|
| off | off | unchanged | no | no |
| off | on | CLOSED | no | yes |
| on | off | GRAPH | yes after structural validation | no |
| on | on | CLOSED_GRAPH | yes after structural validation | yes |

An arbitrary immediate does not grant either permission. For graph labels,
the whole function must still pass AIR validation and every metadata,
relocation, position and clobber guard. For a closed named-home target
set, the independent successor and raw-fragment guards must also pass.
The native emitter ignores this annotation; the portable bundle interpreter
already rejects assembler fragments. No portable bytecode support for native
assembler is claimed. Backends without those experiments are unchanged.

The experimental copy affinity for named homes and cluster call-splitting
are not part of this candidate. Older timing reports on different bases
are not measurements of this composition.

## Why these are not an optimization preset

On the historical 0e52005+affinity baseline, enabling named-home reuse
and block-local provenance together reduced equal-weight runtime by 1.90%
across eleven workloads, but made portable scalar xxHash 14.32% slower
at -O3 on a Ryzen 7 7745HX. A follow-up held the accumulator loop address
fixed: most of the home-reuse-only penalty disappeared, whereas swapping
the provenance-generated accumulator alone still cost about 17% at that
placement. Fewer instructions or spills do not guarantee lower latency.
On a different baseline (e034da7) and at -O2, the independent inner-scope
promotion helped scalar xxHash instead; see c23-nonentry-scalar-lifetimes.md.
These are different experiments, not a five-switch speedup prediction.

## Embedders requesting x64 statistics

The native calling conventions, `AirFunction` layout and portable encoding
are unchanged. The optional `AirX64OptStats` struct, however, gains three
home-reuse counters before its existing rematerialization fields. Its size
and subsequent field offsets change. Rebuild consumers that allocate or read
this struct against the matching headers and library; do not pass an old
binary's stats buffer to the newer library.

Ordinary native x86-64 O3 also considers conservative integer and certified-load
LICM on functions **already admitted** to scalar cross-block SSA residency,
without replacing an existing private-slot LICM request. This does not broaden
small-function SSA admission. `--no-air-licm` vetoes both LICM paths.

Native x86-64 SysV C O3 also defaults to the I-cache block layout, separately
from SSA and LICM. An explicit `--no-air-icache-layout` vetoes it, including
the preexisting measured PGO layout. Ordinary O2, FAST scheduling, JIT, mixed
ABI functions and other targets do not acquire a new implicit layout policy.
Explicit requests keep their existing meaning.
