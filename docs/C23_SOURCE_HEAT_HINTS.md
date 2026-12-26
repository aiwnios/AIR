# Source heat in the native C pipeline

On x86-64 SysV, AIRcc can use an explicit `__builtin_expect` at -O1 or above to make the predicted branch fall through. For example, with `if (__builtin_expect(!!x, 0)) return left(x)+11; return right(x)+13;`, the relocation for the call to `right` comes first. Change the expectation to 1 and the call to `left` comes first. The expression still returns its original value. Neither edge is unreachable, even for an explicit probability of zero or one.

## Priority and scope

1. A matching measured profile wins, including over a source guess that disagrees with training. The compiler does not create fictitious branch probabilities or execution counts in the PGO arrays.
2. An explicit branch hint wins over a cold callee. Without an explicit hint, if exactly one direct, single-predecessor successor calls a known `__attribute__((cold))` function, the other successor is preferred (90%). Shared joins, indirect calls and functions with switches or computed gotos do not trigger this inference.
3. Without either hint, normal layout policy applies. O0 and the `--no-air-source-heat-hints` opt-out do not request the source placement pass. The opt-out does not remove recognition of the source syntax or attribute queries. Unrelated frontends and other architecture backends are not opted in.

`__builtin_expect` defaults to 90% confidence that the **value equals the expected integer**. CIR annotations carry the probability that a branch condition is true, in thousandths. For expected zero this is the complement of the supplied confidence; for a boolean it is exact either way. For an unrestricted integer and nonzero expected value we know only a lower bound for nonzero: carry it if it exceeds 50%, otherwise omit the hint. The three-argument builtin accepts a constant probability in [0,1]. Normal negation, reversed AIR edges and truth-preserving casts remap the prediction. Narrowing casts and unsupported expression shapes discard the prediction rather than inventing one; operand evaluations are not elided.

GNU function attributes `hot` and `cold` select `.text.hot` and `.text.unlikely`. Contradictory attributes are treated as neutral. A user-specified section, per-function sections and retained sections still win; explicit function alignment is preserved. A matching profile supersedes the source temperature. No particular final address is guaranteed after linking.

## Implementation boundary

The expression, CIR branch and function records carry typed source annotations. The append-only optional `AirFunction.source_hints` pointer is borrowed for synchronous generation; users of the C struct must rebuild. It is not a new AIRBC or profile field. An AIR source-edge entry has a target, source line and a one-biased per-mille probability; a guarded accessor requires a matching block index, JNZ and target/line identity. Pure value renumbering does not destroy a surviving edge. The deferred deep clone drops annotations; unsupported transformations may lose opportunities. Prediction is advisory and never changes legality.

The cheap emitter builds an order only when the function has a usable hint. Entry remains first; unannotated branches prefer lexical fallthrough. Existing native jump fixups maintain the CFG. No padding, repeat compilation or expensive global layout pass is enabled by this feature. Switches, address-taking of labels, indirect jumps, raw asm, setjmp and debug/CFI block reordering are excluded. Explicit I-cache layout also consumes the resolved source probability below PGO and above its old static estimate. Source layout counters are separate from measured-PGO counters.

## Verification on upstream 5acb5bae1c12e800aff24bfcb40cfeca971192ea

- `air_c23_source_heat_hints`: 9 predicate shapes × 4 optimization tiers; GNU objdump relocation order, ELF sections/alignment, and executables compared against host-compiled expectations for inputs -5 through 299. Tests include nested short-circuit evaluation, side effects, reversed truth, narrowing, bounds on probabilities, two cross-target assembly comparisons, direct cold calls, and profile generation/training that contradicts an explicit expectation.
- `air_c23_native_pgo` and `air_x64_icache_layout` also pass. The backend test exercises measured precedence and invalid/changed edge shapes.
- Real projects: the stock compiler, candidate and opt-out each matched the GCC reference for Lua, zlib, KISS FFT, stb and cJSON at O2 and O3 (10/10 workload configurations each). Of 102 paired objects, 22 changed, all in Lua (11 per tier). With the opt-out all **102/102** objects exactly matched stock.
- This is correctness and activation evidence, not a runtime benchmark or a claim that every reordering is profitable. The compiler does not promise a designated fallthrough where a target is already committed to another trace, or when a hint no longer matches an edge.
