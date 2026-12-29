# Retire the redundant private-frame XOR selector

The build-time selector census used official AIR `ecde31b1d15f42e62a3edb4f90d62f35abe76fab`, release GCC-built AIRcc, and the same 85 pinned real translation units for every arm: 61 core (Lua, SQLite, LZ4, xxHash, zlib, cJSON, kissfft, qoi, stb, minimp3) and 24 selected Git/CPython translation units. At O2, O3 and O3-aggressive the default compiler was compared to a separately built compiler with all three optional x64 selectors available, then each selector enabled alone by its driver flag.

The initial alternative build revealed a correctness defect even with **all three selectors explicitly disabled**: the obsolete `X64_XOR_FRAME` negative spill sentinel collided numerically with the direct integer return-to-RAX sentinel `X64_RET_RAX` (-14). Ordinary `return a+b`, `return a-b`, `return a&15` and `return a^b` emitted `xor eax,[rbp]`, instead of their actual operation. For inputs 3 and 5, GCC and stock AIRcc produced 8, 18446744073709551614, 5 and 6; the contaminated build did not. The ordinary stock build never enabled the experimental macro, so its outputs were unaffected. The test corpus includes further return and aliasing controls.

To assess benefit independently of the collision, the test-only control allocated a unique sentinel and checked the opcode at emission. Its all-selectors-vetoed object outputs were exactly equal to stock for all 255 compiles. With only the repaired frame-XOR selector requested, **all 255 object files were still byte-identical**. The newer general memory-operand combine and allocation path remain; there is no measured reason to retain this old specialized matcher. The corrected narrow equality and indexed dispatch selectors, in contrast, change emitted code and deserve their own measurement. They are not removed here.

Remove the old build gate, driver spelling, special spill marker and matcher. Bit zero of `AirFunction.x64_select` remains retired rather than shifting the other selectors' numeric values. Keep raw AIR SysV/Win64 arithmetic and guard-page/aliasing correctness coverage; expand the early-return GCC oracle with direct arithmetic returns at O0, O2, O3 and O3-aggressive. This is a removal of a default-off experimental route, not a change to the stock optimization policy.

## Retire the separate one-arm expression-placement experiment

The optional edge-placement build changed only Lua's `lapi.c` at O2 and O3 (253/255 exact objects, all 85 at O3-aggressive). On seven rotated CPU12 pairs against the stock objects using the same linked Lua sources and a GCC-compiled API harness, only a focused O2 floating-number conversion path showed a consistent 4.21% cycle decrease; the O2 whole lookup/sort workload regressed 1.49% (A/A -0.19%, 1/7 wins). At O3 the six conversion cases ranged from -0.36% to +11.52% cycles, including +3.90% and +11.52% regressions in all seven pairs; the whole workload was +0.54% (A/A -0.01%, 2/7 wins). The checks match the independently built GCC oracle. This tiny pre-allocation transform is not a suitable default at current O3 or aggressive policy. Remove it and its build switch rather than carrying a separate unprofitable experimental pass. Keep the general branch result and unread-private-slot correctness tests. Retain the conservative integer-effect whitelist, which is also consumed by frame-reload and CFG proofs.

## Retire the separate narrow equality-load selector

After fixing the unrelated frame-XOR marker in the control compiler, isolated narrow equality-load selection changed 29/85 O2 and 28/85 objects at each O3 tier. The 663,042 narrow equality guard-page tests passed, but both independent full SQLite workload digests were wrong at O3: the selector returned 0 versus 85940939 on SQL scans and 0 versus 40959358 on indexed queries; stock AIRcc and GCC matched. Lua O3 was 2.16% slower (A/A +0.80%, 1/7 wins). Remove this old default-off matcher and its selector bit, preserving ordinary integer memory-operand combine and the 663,042 semantic controls. The low-level instruction encoder remains reusable. This avoids treating a successful narrow unit test as sufficient evidence for the general allocator path.

## Retire the separate private-byte slice lowering experiment

The CMake-only private byte slice path predates the shared local provenance/SSA design; building it causes the normal block-provenance prepass to return immediately across all functions, not only switches that actually admit a slice, and gates other scoped home planning. The original 138,767 GCC semantic comparisons pass. Nevertheless, stock versus enabled changed 11/85 O2, 42/85 O3 and 58/85 O3-aggressive objects; O3 minimp3 gained 6.91% retired instructions and regressed 9.36% cycles in all seven paired runs, Lua +1.72% cycles, SQLite scan +1.80%, index +0.83%; the O3 stb result (-2.52% cycles, essentially unchanged retired instructions) is insufficient to justify disabling regular provenance for all functions. Remove the independent direct lowering and compile-only gate, keep generic arithmetic/memory lowering and the complete 138,767 semantic tests. A future useful byte extraction should be integrated into unified SSA rather than bypassing `lower()`.

## Retire the separate indexed label-table dispatch selector

At every tested tier this selector changed only two of 85 objects (Lua lvm
and CPython ceval). A scaled indirect memory JMP did not improve dispatch on
this compiler: Lua O3 took 5.10% more cycles and 3.73% more instructions;
aggressive O3 took 3.77% more cycles and 3.88% more instructions.
CPython 3.15.3 ceval's O3 text grew from 161482 to 166730 bytes despite
260 scaled memory jumps. Rebuilt just ceval for each arm using exactly
the existing CPython configured headers, and relinked copies of the
same libpython archive and launcher. Dict and graph workload outputs
matched the independently built original interpreter. Across seven
rotated CPU12 triplets, dict regressed 4.75% cycles (A/A +0.09%; instructions
+1.76%) and graph regressed 18.16% (A/A +0.06%; instructions +3.26%); zero of
seven wins on both. Retire the build switch, selector, and specialized
matcher rather than duplicate address-mode planning. Keep the low-level
encoder, graph allocation, label masking and every mutable-dispatch and
side-effect test. Do not repurpose the retired selector bit or spill marker.

## Final stock-policy gate

Rebased the five retirements onto official main
`fc9bbe74fe6043bf3ca077a3db9b9307957c6dcd`. With the shared
integer-effect predicate retained, a fresh Release build and thirteen
focused CTests pass, including placement, frame XOR, narrow loads,
private-byte dispatch, computed goto, graph allocation, selector
tiers and scoped scratch. The same 85 pinned TUs under O2, O3 and
O3-aggressive produce **255/255 byte-identical object files** versus
the freshly built unmodified main compiler. No change to stock codegen
was observed in this corpus. The optional backward-layout experiment
remains available: LZ4 O3 improved 2.99% in cycles, but SQLite index
regressed 2.1%; evidence is mixed, so do not promote it.

## Fixed build and native SSA policy

Rebased the cleanup onto official main `0d8f1423fa6e37ae576f4968da2fd54512f3bfb0`
with the independent frontend and backend compile-time series. Four already
validated, default-on implementations no longer have CMake on/off switches:
loop-PHI branch proofs, loop-header test proofs, guarded unrolling on SysV
x64 only, and the large C home-binding vector. Ordinary optimization-tier,
architecture and per-function admission checks remain. Keep the separately
measured mixed-result backward-layout opt-in and regular host-tool,
allocator, target, sanitizer and integrated-assembler build settings.

The native scalar residency allocator uses `AirCrossRequest.native_scalar_residency`
and the producer's existing typed cross-SSA/allocate feature selections. It
is the default for eligible native SysV x64 C at O2 and O3, not an ambient
environment or CMake choice. The old `AIR_X64_SSA_RESIDENCY`,
`AIR_X64_SSA_LICM` and `AIR_RA_DEBUG_FUNCTIONS` overrides are retired. Trace
and verification controls remain diagnostic. The native SSA-specific SROA
copy-out/snapshot, cross-SSA LICM and loop-forward paths require the parent
cross-SSA and allocation requests and a non-FAST schedule. An explicit
child request cannot revive a disabled parent. The independent basic CIR
SROA and legacy AIR LICM remain available; a smaller function may use its
certified local fallback when the native policy is requested without a
successful large-function allocation trial. No target/ABI eligibility was
widened. The typed cross-SSA/allocate controls are retained for target
policy and differential tests, not duplicated in the environment.

The combined clean source checkpoint `d2bb9c99` passed all 26 focused tests,
including exact retired-env/typed-parent/FAST assertions, and 348/348
freshly compiled byte-identical objects (87 pinned TUs at O0, O2, O3 and
O3-aggressive). The reference compiler was built from exact 0d8f1423 (SHA-256
`5980df1a70bf9a8a8e9365da15f3534be603fd1149988308173e7a32245a8a90`). No
runtime speedup is implied by identical code. Full local non-JDK CTest
had 569 passes, three skips and the same two inherited fixture failures.
Those corrections belong to a separate test-only commit.

Strict native self-host at the same code checkpoint compiled and verified
56/56 TUs at each of stages 1, 2 and 3, with all 59 stage-2/3 digests matching
and three smoke/driver/preprocessor checks per stage. Separate test-only
commit `56e6764f` repairs the obsolete 16-bit descriptor mask truncation
and explicitly carries AVX permission in the counted-vectorization tests
while retaining the negative ISA gate and host-execution guards. The final
non-JDK CTest rerun passed **571 tests, three intentional skips, zero failures**.
No code-generation source changes were necessary to repair these tests.
