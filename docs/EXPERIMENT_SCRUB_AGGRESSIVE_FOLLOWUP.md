# Why does the dead-body scrub gain slots at aggressive O3?
Owner follow-up, Dec 29–30. Exact standalone patch c0849af7 on AIR 9e2d4cb1; no new optimization enabled.

AIR's report counts **reserved 8-byte temporary spill-bank words**, not explicit frame memory instructions or dynamic spills. It does not include ordinary virtual homes, callee-saved registers, or post-binding release of a reserved word. Different allocator policies at O2, O3 and explicit aggressive O3 also make absolute cross-tier slot counts inappropriate.

## Exact same four backend inputs, all three tiers

| Tier | Reserved spill words A→P | Machine-code bytes (P−A) |
|---|---:|---:|
| O2 | 21,946→21,935 | −4,904 |
| O3 | 7,952→7,954 | −4,471 |
| O3-aggressive | 8,053→8,060 | −4,671 |

These are cir_air.c, src/air.c, src/x64_sysv.c, src/x64_win64.c, not the wider 55-TU O2 subset. The aggressive +7 combines **+21 and −14** words:
- Three TU-internal copies of air_eval_icmp_width each +3 words.
- regword_note specialization +3, air_unroll_loop_impl +1.
- Four x64_put_rex_opt specializations +6 total; two x64_movzx_rr +2 total.
- air_cross_build_slots −6, varg_rax −1, zmm_store −7.

Disassembly of the changed-slot functions (plus cmp at all tiers) counts frame references syntactically as non-LEA instructions addressing through RBP/RSP, excluding implicit PUSH/POP; derived-address memory traffic is not classified. O2 830→360; O3 790→345; aggressive 772→340. This is a static count, not runtime weighting. E.g. at aggressive air_unroll_loop_impl +1 slot but static frame refs 512→295. zmm_store 169→0. Only small encoder helpers actually introduce new explicit stack accesses among the positive contributors.

## Exact causal chain in a minimal, acyclic, typed integer switch

icmp-mini.c uses the width-mask inline, 64-bit inputs, sign-bit XOR and the switch cases of AIR's air_eval_icmp_width. It reproduces the real report at aggressive exactly: stock 14 AIR blocks/59 values/446 bytes/0 words; scrub 12/52/388/3. It scrubs one CIR body; never runs a loop transform. The same compiler and input switch at O2 uses local allocation, 73→66 values, 14→12 blocks, 456→446 bytes, 0→0 words. Ordinary O3 uses global allocation, 73→66 values, 446→432 bytes, 0→0 words.

Native verbose aggressive output: scoped mem2reg admits one more local (0→1); initial lowered values 81→70; SSA slots 7→8, folds/dead 0→1 each. For this mini, allocator census and feature ablations show:
- --no-air-direct-locals removes the aggressive-only slot regression, but retains more AIR values.
- --no-air-global-regalloc also removes the reported +3 words.
- Disabling LICM, loop unrolling, cross SSA, cross allocation, vector SSA, regional split, graph allocator, direct scalar homes, or changing egraph/full/fast schedule does not remove +3.
- This is not a loop transform, e-graph retry, pressure inferred from code length, or PC layout issue.

Both diagnostic builds replaced only x64_sysv.c's host object. Emitted candidate **and** control mini objects byte-match their original files. The first captures final allocation; the second captures immediately before and after x64_bind_slot_results, invoked in x64_layout.h:3685. At aggressive:
- A: 7 AIR vars, 1 virtual-home word, 0 spill words; saved mask 0x7008, frame adjustment 48 bytes.
- P: 7 AIR vars, 0 virtual-home words, 3 reported spill words; saved mask 0x1008, frame adjustment 32 bytes.
- Before binding, global allocation places three AIR_ARG values in temporary slots: cc (0), a (1), b (2).
- After binding, only cc remains in slot 0. a and b are bound directly into physical registers serving their VSET destinations. No segments or ordinary spill IDs survive referencing slots 1 and 2. a->slots remains 3. Both are unused reserved words! This proves the source of the apparent +3 rather than guessing from final disassembly. There is one real store/load pair for cc in both arms (baseline virtual home, candidate spill home), and two fewer pushed/saved registers per call.

Dynamic check of the mini: 2 million calls, all 12 switch selectors, independent GCC checksum, 5 rotated A/A/P groups on CPU12 and timing lock. All outputs match. Retired instructions:
| Tier | A | P | Delta |
|---|---:|---:|---:|
| O2 | 142,804,896 | 138,804,891 | −2.80% |
| O3 | 138,804,879 | 132,804,877 | −4.32% |
| O3-aggressive | 138,804,633 | 126,804,628 | −8.65% |
Retired branches −18.58% each tier. A/A instruction noise is at most 0.000007%. No cycle speed assertion with loaded sibling SMT.

## Real small encoder counterexample

Extracting independent source snippets caused the frontend to inline away the interesting private specialization, so the exact real helper objects were used instead. The unchanged and treatment x64_sysv.o emitted by AIRcc were copied and the two internal symbol names renamed/globalized **only** in test copies. Linked ordinary GCC C caller plus independent reference and published stock libair.a. Actual encoding outputs checked on 2M calls with all register numbers 0..15, both always-room and variable capacity incl failure. x64_put_rex_opt__air_spec_5 is tested using its actual W=0, X=0 specialization; x64_movzx_rr is exercised at width=1, not treated as an externally callable arbitrary function. Width=2 is outside this extracted specialization's verified input contract (both stock and scrub independently ignore it); no correctness regression attributed to scrub there.

Five A/A/P runs on these exact emitted symbols: aggregate harness instructions +2M on rex spec5 (one per call, +0.90% ample buffer / +0.85% tight). Both have identical output to GCC and no branch count change. Width1 movzx harness instructions essentially unchanged despite new stack accesses. These are isolated internal-helper observations, not the performance of self-hosted AIR compiling user programs. No cycle or runtime broad-project claim.

Recommendation: keep scrub experimental (including O2/O3) until broader matched runtime/compile gates justify defaults. Aggressive is not invalidated by the +7 words. The stale bank reservation suggests a separate possible improvement: shrink a proven-unused suffix after all late bindings, considering every actual segment, move, multiword spill, scratch and ABI use. Do not fork the allocator or add blanket scrub veto merely to make the reported word count smaller. No new code patch for this follow-up.

## Whole common-symbol sweep

All sized local/global text symbols common to A and P in each input, with emitted duplicate header implementations counted per TU. The sweep found no unmatched symbols in either arm. It parses disassembly within symbol-sized bounds, so it avoids counting alignment between symbols as function instructions. It measures the syntactic frame-reference count above, not unique stack slots or all possible derived-frame addresses.

| Tier | Common emitted symbols | Static instructions A→P | Explicit frame references A→P | PUSH sites A→P |
|---|---:|---:|---:|---:|
| O2 | 2,794 | 1,617,066→1,615,980 | 257,358→256,684 (−674) | 15,754→15,748 |
| O3 | 2,789 | 1,529,545→1,528,582 | 190,976→190,401 (−575) | 16,388→16,382 |
| O3-aggressive | 2,789 | 1,547,763→1,546,720 | 189,327→188,761 (−566) | 16,392→16,378 |

Thus even when counting the complete emitted common-symbol set, explicit stack references fall at aggressive O3. No new application benchmark was needed to establish that narrow fact. The prior 160-TU native comparison, 10-project replay, TinyCC upstream and strict self-host evidence are in REPORT.md. New compile timing was withheld because CPU13 remained occupied by unrelated work. These results argue against a scrub profitability veto driven by the reserved-slot metric alone.
