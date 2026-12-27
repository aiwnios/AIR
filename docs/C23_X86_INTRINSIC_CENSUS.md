# Native x86 intrinsic census

Base: AIR 33a4848f0caab72c60365881c154fb2bbdd60254. The 512-bit GNU
vector ABI, and legacy AES/PCLMUL, are separate changes. See also
[C23_X86_VECTOR_OBJECT_ABI.md](C23_X86_VECTOR_OBJECT_ABI.md).

## Final census and contracts

[Sorted per-name table](C23_X86_INTRINSICS_GCC14.tsv): all **6,196** public
spellings in the enumerated GCC 14.2 SSE through SSE4, AVX, AVX2, AVX512
family, FMA, AES/VAES and PCLMUL/VPCLMUL headers are declared. 679 were
already declared on the base, including GNU object-like aliases. These are
API names, not distinct instructions, not a coverage claim about every
possible input, and not a promise to implement unrelated x86 extensions.
The header column identifies the precise GCC pragma region, including e.g.
standalone `-mcrc32`. The two EVEX encoding-width switches are not CPUID
requirements. Regenerate with `python3 tools/x86_public_census.py --gcc gcc
--tsv /tmp/isa.tsv` against GCC 14.2.0. The installed AIR headers do not
depend on the presence of GCC or Clang headers. Include `<immintrin.h>`
for the AVX/AVX512 families; GCC's internal AVX leaf headers aren't
standalone public includes.

Of 6,196 rows, **5,158** have host-eligible feature contracts on the EPYC
9V74, and **1,038** require a feature absent from that host. These particular
numbers are eligibility, not assertions about what ran. The family-specific
observations below report actual execution, and distinguish byte comparisons,
MXCSR checks, independently assembled instruction oracles, and target-only
assembly checks. AVX512FP16, ER, PF, VP2INTERSECT, 4VNNIW and 4FMAPS have no
local hardware execution. Some removed KNL and GNU-only spellings do not
exist in Clang 19. No PE/COFF execution or general Microsoft vectorcall
claim is made. The normal native x86-64 ABI has an SSE2 baseline: compiling
an entire SIMD program with SSE2 explicitly disabled is **not** certified
by those minimum-header flags. `-march=native` currently recognizes only
AIR's existing CPU feature inventory; explicitly name extra extension flags
when appropriate.

The header exposes the source *names* to baseline x86-64 TUs. Generated
operations check the effective feature set inside the calling function.
A GNU `target` attribute does not change predefines; a GCC target pragma
publishes the new predefines until pop/reset. Incompatible required features
veto inlining. A by-value wide vector crossing a SysV ABI boundary at
incompatible widths is rejected, not silently sent to the wrong register.
Pointer-based dispatch with a baseline caller and targeted body is supported.
Where an existing AVX helper in an AVX2 TU uses a typed AVX2 implementation,
the compiler may conservatively reject inlining it into a function restricted
all the way to AVX1. Use a separate AVX1 translation unit in that case.

The scoped dispatch regression executes baseline and hardware-eligible
AVX2, AVX512BW and AVX512VL functions from a separately compiled host TU.
Additional positive/negative compiles check feature downgrades, absent ISA
for immediate forms and incompatible wide ABI edges.

Finally, `_mm_stream_pi` and `_mm_maskmove_si64` in x86-64 SSE2 mode use
non-temporal GPR/XMM stores without disturbing preexisting x87 state.
The native regression executes 4,352 guard-adjacent masked stores and uses
FXSAVE with one nonempty x87 register: AIR and GCC return tag bytes 80/80;
Clang 19 returns ff/ff because its implementation enters MMX state. Both
reference implementations agree on written memory.

## AVX-512 vector/mask-only, non-immediate forms

The maintainer generator reads public C signatures and target contracts from
the GCC 14.2.0 x86 intrinsic headers, then compiles isolated byte-array
wrappers to identify native instructions. AIRcc consumes only the checked-in
header and its own frontend/assembler. It does not invoke GCC to lower C.
A recipe may use registers, flags and explicitly named operand addresses
only. Reject stack pointers, constant pool references, unknown registers,
control transfers, and addresses other than isolated object bases. Record
all clobbered registers. The two packed double absolute-value forms are
hand-written, removing any constant-pool dependency.

There are **2,627 new APIs in this particular slice**, not 2,627 opcodes or
the complete AVX-512 API. An exact per-name machine-readable inventory
(return type, argument types, required features and instruction sequence)
is produced by:

```sh
python3 tools/gen_x86_intrinsic_forms.py --gcc gcc --manifest /tmp/avx512-forms.json
```

The feature predicates are preprocessor gates *and* actual compiler ISA
checks, so defining __AVX512BW__ by hand does not grant BW instructions.
Named x86-64-v4 establishes F/VL/BW/CD/DQ, not every AVX-512 subextension.
Object-oriented wrappers intentionally favor exact ISA semantics over
optimizing away local snapshots; no throughput claim is made.

### Hardware oracle

```sh
python3 tests/c23/x64_intrinsic_form_oracle.py --air build/aircc --ref gcc
python3 tests/c23/x64_intrinsic_form_oracle.py --air build/aircc --ref clang-19
python3 tests/c23/x64_intrinsic_form_oracle.py --air build/aircc --ref clang-19 --fma213-oracle
```

The test on Linux x86_64 uses disjoint AIR and native reference translation
units and checks all defined result bytes and surrounding canaries, together
with MXCSR status flags under all four rounding modes. Merge, mask-zero,
alternating masks, signed zeros, infinities, denormals and signaling/quiet NaN
inputs are exercised. Widening casts do not specify their upper lanes.
Unsupported hardware is explicitly segregated from executed coverage.
Host: AMD EPYC 9V74, GCC 14.2.0 x86_64-linux-gnu, Clang 19.1.7
x86_64-pc-linux-gnu. Native AVX-512FP16 execution is not available here.

Clang 19 differs from both GCC 14 and Intel's specified operation on eight
masked memory-operand scalar FMA/FMSUB/FNMADD/FNMSUB forms: the Cartesian
product of _mm_maskz_{fmadd,fmsub,fnmadd,fnmsub}_{ss,sd}. An independent
two-TU reduction with active lane inputs 2, 3 and 5, plus upper lane 17,
returns (11,17) in AIR and GCC, but (13,17) in Clang for the SD add form.
The unfused interpretation is not at issue: these are exactly representable.
Clang's optimized FMA132 memory operand for this shape is C instead of B,
so it computes A*C+B. Other call shapes can return 11 even under Clang.
[Intel's reference, p. 1183](https://www.intel.com/content/dam/develop/external/us/en/documents/cpp_compiler_classic.pdf#page=1183)
defines the active result as fused A*B+C, copying the top lane from A. The
plain Clang command retains the observed mismatches. The optional third
command independently checks those eight using FMA213 hardware with explicit
operand roles; it does not change the compiler or silently bless a mismatch.
For Clang's differently named equivalents of _kunpack{b,w,d}_mask{16,32,64}
the oracle explicitly uses _mm512_kunpack{b,w,d}.

A different oracle discrepancy is valid: in lane 4 of `_mm512_mul_ps` given
two quiet NaNs `0x7feea1dc` and `0x7ffe72e1`, AIR/GCC select the latter,
Clang the former. Both report MXCSR `0x3fb8`. The inputs are replayed
explicitly. Only for this binary multiply when *both* inputs are NaNs may
the two distinct, correctly quieted input payloads be interchanged. All
other output bytes, status flags and canaries must still match.
`--strict-nan-payload` reports the raw bitwise disagreement.

Out of scope of this particular count: scalar result/argument forms, immediate
controls, pointer and indexed memory operations, FP16/BF16, ISA detection on
other hosts, and foreign calling conventions. Header names and an artifact's
presence must not be reported as native execution coverage.

## Additional non-immediate register forms

The generator also covers 619 more forms: 531 AVX512FP16, 34 AVX512BF16,
8 VAES, 15 SSSE3, 13 SSE2, 9 AVX and 9 AVX2. These counts exclude APIs
already defined in the pinned base. FP16/BF16 GNU vector types preserve
their different scalar identity and lane widths. Both target spellings and
the feature-closure checks are shared with the driver. Conventional
pmmintrin.h/tmmintrin.h/smmintrin.h/nmmintrin.h include names are supplied.

For the resulting 3,246 recipes the EPYC host executed 2,715 per reference,
130,320 whole-buffer and MXCSR checks each (GCC, and Clang with the explicit
FMA213 reference). All 531 remaining functions were compiled and assembled
with AIRcc, GCC and Clang, **not executed**, as the CPU lacks AVX512FP16.
Use the same oracle runner with `--feature avx512fp16 --compile-only`
for that slice. No general overloaded C-vector arithmetic or optimization
of these register recipes is implied.


## 192 packed memory forms

This unit handles loads/stores, masked merge/zero, expand-load and
compress-store for 128/256/512-bit forms. Only names present in the
public native headers are generated. Raw pointers stay address operands
until the actual masked instruction; there is no eager full-width load or
store. An 8-bit mask is widened to a private 16-bit object for KMOVW. All
ASM memory effects are explicit.

`tests/c23/x64_intrinsic_memory.py --air build/aircc --ref gcc` compiles
two independently defined accessors and compares both to scalar lane and
packed-prefix semantics. It varies alignment and masks, checks untouched
bytes around each object, and puts a protected page after the accessible
prefix. All-off memory operations may point at the inaccessible page;
partially active unaligned operations may end directly at its edge. On the
EPYC host all 192 APIs ran in 20,322 cases each with GCC and Clang. A test
crash is a failure, never counted as a pass. These numbers do not include
indexed gathers/scatters.


## 254 single-immediate forms

The generator recognizes comparison predicate, ternary logic, FP class,
range, fixup, shuffle/permute, align and both wide carryless-multiply
families. It requires two separately compiled, distinct control values
to differ only in the template immediate. AIRcc checks the C integer
constant expression and its allowed range before passing it straight
through to that instruction. Parameters are evaluated once.

The full x64_intrinsic_controls.py --all-controls test executed **all**
40,768 legal control instantiations of 244 hardware-eligible APIs:
1,956,864 full output/MXCSR/canary comparisons per GCC and Clang
reference. Ten FP16 forms were not hardware-executable. Clang uses strict
FP because otherwise it replaces always-true/false compare predicates with
constants and drops MXCSR effects. For the two 256-bit masked VSHUFPD
forms, GCC accepts any imm8 but Clang diagnoses controls above 15; only
the lowest four bits matter. The Clang oracle applies I & 15 there and
AIR and GCC receive the original complete byte.

## 503 rounding/SAE and 249 scalar-register forms

Round/SAE instruction domains are different: probes enumerate accepted modes
individually and the frontend rejects other controls. On AMD EPYC 9V74, all
268 hardware-eligible APIs passed all 1,430 accepted constant expansions
(68,640 complete outputs plus MXCSR) against GCC 14.2.0. Against Clang 19.1.7
in strict FP mode 221 matched directly. In the 47 disagreements, masked
arithmetic, including conversions and square roots, may be emitted unmasked
and blended after execution: inactive lanes then set spurious exception flags.
Some Clang VCVTPS2PH forms omit EVEX SAE. For example, on a masked-off unsigned
integer rounding use, the raw Clang oracle reported MXCSR 0x1fa0 while AIR
and GCC (masked instruction) reported 0x1f80. Run with and without
`--rounding --instruction-oracle`: the latter reference explicitly writes
the documented architectural inputs, mask, addend and rounding mode and then
compares all 48 buffer/FP environments per control. All 268 then pass; this
is *not* a claim of exact agreement with every raw Clang header expansion.
The 205 FP16 APIs (1,013 forms) assembled in AIR, GCC and Clang; the 30 KNL
AVX512ER APIs (60 forms) assembled in AIR and GCC. This CPU cannot execute
either. Clang 19 rejects `-mavx512er`; that is not an execution pass.

Scalar register forms include mixed scalar/vector arguments and results.
For horizontal floating reductions, GCC 14 and Clang 19 do not always
choose the same operand ordering and NaN result. Intel Intrinsics Guide
3.6.9 specifies a recursive low-half/high-half tree for REDUCE_MIN/MAX/ADD/MUL.
Native packed lowering uses that order; the independent reference spells
out the given tree using scalar instructions, including the input order of
MIN/MAX for unordered and signed-zero cases. Masked ADD initializes inactive
lanes to zero. This intentionally does not blindly match GCC's reductions.
On the EPYC all 210 hardware-eligible APIs passed 10,080 observations per
reference (`--scalar --intel-reductions`); 39 FP16 APIs assembled in all
three compilers, without execution. For GNU's two SI64X aliases the Clang
reference uses its corresponding SI64 spelling; for 16-bit AVX2 horizontal
reductions Clang's own headers need additional VL/BW while AIR remains at AVX2.
Reference: [Intel Intrinsics Guide](https://www.intel.com/content/www/us/en/docs/intrinsics-guide/index.html),
download 671338 SHA-256 `4de3a0c59a944f153f6dc47cfb2d0e455ef16e54a8878f8882db82237947f5e7`.

## Masked narrowing stores

The 54 truncating, signed-saturating and unsigned-saturating conversion
stores write only active, narrowed lanes directly through an address. The
test uses independent integer saturation bounds, compares entire destination
buffers (including unmodified bytes) and exercises all-off and mixed masks
next to an inaccessible page. All 54 matched each GCC and Clang, 48,384
cases per reference, including boundaries near signed and unsigned extrema.

## 112 signed indexed data gathers/scatters

All 32 AVX2, 32 AVX512F and 48 AVX512VL public data gathers/scatters use
distinct index, destination/data, and destructive mask registers. The pointer
is not dereferenced in C; masked-off addresses need not be accessible. AVX2
uses the sign of each vector-mask lane; AVX512 uses a predicate mask. Scale
must be the constant 1, 2, 4 or 8. GCC and Clang references each passed all
112 APIs in 25,088 cases against an independent byte-addressed memory model.
Checks include negative indices, narrow destinations with unused upper
lanes, duplicate gather addresses, protected pages on both sides, different
legal scales and unaligned bases. Scatter tests deliberately avoid colliding
active destinations, for which a unique value cannot be required.

## Additional and compound immediates; minimum ISA

397 additional APIs handle ANSI integer constant expressions, including a
separate sign and interval for VGETMANT and independent SAE. On EPYC, all
353 supported API spellings were exercised over 60,756 legal instantiations,
2,916,288 hardware output/MXCSR/canary comparisons per GCC and Clang oracle.
The GCC 14.2 reference for VPERM2I128 imm=0x32 originally issued VMOVAPS
from a deliberately misaligned memcpy source. A reference-only register
barrier isolated this optimizer error; all 256 controls (12,288 cases)
then passed. Clang passed the original unadjusted oracle. Another 44 FP16
APIs (9,632 instantiations) compiled and assembled with all three compilers;
these are not execution results.

The new legacy minimum-ISA paths cover 61 existing SSE3/SSSE3/SSE4 API
spellings that had required AVX/AVX2 unnecessarily. Every spelling was
built with AVX disabled, checked for absence of VEX/EVEX instructions and
executed against both reference compilers (4,368 cases per compiler).

## Mask status results

All 26 KTEST/KORTEST width/flag/extra-carry-output APIs use predicate
registers and capture ZF and CF from the same instruction. Each GCC and
Clang reference matched an independent integer model in 557,056 trials:
every 8-bit pair and selected plus randomized wider values, including the
asymmetric (~A & B)==0 carry condition. Combined-output calls write only
the single output byte; single-result forms do not touch the canary.

## 97 direct GNU intrinsic aliases

A public-to-public alias is accepted only if its canonical spelling is
already implemented, its argument count and target scope are known, and
every argument is forwarded exactly once. Tests compile invocations at
the original ISA minimum, with independently evaluated constant controls.
35 hardware-eligible names passed 1,680 comparisons each against GCC and
Clang. As for their canonical round forms, Clang 19 computes four masked
scalar square roots on inactive lanes and raises an extra invalid exception;
those four use the independent predicated VSQRT oracle when requested. Raw
comparison is preserved. 36 FP16 aliases compiled and assembled with all
three compilers; 26 AVX512ER aliases assembled in AIR and GCC. Neither ISA
was executed and Clang 19 has no AVX512ER target.

## 40 memory-move variants

Partial unaligned scalar moves touch exactly 2, 4, or 8 bytes; scalar loads
zero the specified upper lanes. Paired AVX halves honor the high/low
pointer order and may be noncontiguous. 512-bit streaming loads/stores
use the native non-temporal instructions with no implicit fence; the
reference test issues SFENCE before observing a store. Enabled masked
scalar moves access only the low element, disabled ones can point to an
inaccessible page. Each reference compiler passed 23/23 hardware-eligible
forms and 78,848 full buffer/side-effect comparisons against a bytewise
model. 17 half-precision variants compile/assemble in all three compilers
but are not executed.

### Mixed immediates, constructors and reductions (GCC 14.2 / Clang 19.1.7)
45 additional float/scalar-control APIs: 33 hardware-eligible names, 129
legal immediates total, 6,192 whole-result/MXCSR observations per reference.
12 FP16 names assemble for every legal immediate, unexecuted here. 30
constructors/casts/undefined-result APIs: 17 executable names, 544 comparisons
per reference including side-effecting arguments. Unspecified upper lanes are
not compared. AIR's arbitrary all-zero representation of an undefined result
does not rely on an uninitialized C local. Two more native setr aliases
were regenerated after their canonical constructors became available.

56 horizontal reductions (48 executable and 8 FP16 compile-only). The
independent ordered scalar instruction tree at the same MXCSR passes 2,304
comparisons each for GCC and Clang. Strict bytewise raw-header comparisons
pass 42/48 on GCC and 46/48 on Clang: special inputs distinguish rearranged
floating-point reductions, NaN payloads, signed zero, or exception flags.
When there is no unique result for an unordered reduction, do not claim all
reference compilers agree. For mask=0, we use GNU headers' positive/negative
infinity min/max identity, **not** the ±max-finite identity shown by Intel
Intrinsics Guide 3.6.9 pseudocode. Compile tests/c23/x64_intrinsic_empty_reductions.c
at -O2 -mavx512f: on AIRcc/GCC/Clang, with sNaNs behind a dynamic empty mask,
the raw min/max f32 results are 7f800000 / ff800000; f64 are
7ff0000000000000 / fff0000000000000; MXCSR exception flags are zero.

One dependency closure now controls both the x86 macros and final backend
features. As in GCC 14 and Clang 19, -march is the baseline; explicit -m
switches override it in either order. -mfma -mno-avx disables FMA3, whereas
the reverse enables it. The unfused multiply witness allows legacy MULSS/SD
and VEX VMULSS/SD but still forbids FMA contraction. Clang 19 additionally
enables legacy FMA when requesting AVX512F; GCC 14 and AIR do not. This
distinction is explicitly asserted, not ignored, in the 20-case option matrix.
The unchanged base fails five of the cloud environment's non-JDK CTests
(system GCC frontend, case-range and constexpr reference tests, and two ptrace tests).

Knights Landing/Mill and VP2INTERSECT: 40 explicit, non-stub APIs. AIRcc
and GCC assemble/disassemble 152 instantiations with exact opcode, vector
width, consecutive register-group encoding, paired masks, forced VSIB scale
and valid hints. Clang 19 still supports the six VP2INTERSECT interfaces;
the other 34 target interfaces have been removed. No execution is claimed
on this host. The VSIB pointer is passed to the actual prefetched address,
and masked 4-register instructions read their 128-bit memory source directly.

## Edge forms: operand signs, predicate masks and embedded rounding

80 additional names cover EVEX scalar signed fused operations, ternary logic,
VNNI/BF16 aliases and conversion/comparison edges. For the 53 executable
forms the prescribed FMA213/FMA231 operand order, mask/zero, SAE and memory
outputs matched independent GCC and Clang register-constrained hardware
oracles for 124,128 observations each. The 23 FP16 and four ER names were
assembled only (Clang 19 no longer supplies the ER interface). Raw GCC 14
sometimes negated operands instead of encoding a signed FMA, changing NaN
signs; raw Clang 19 also changes exceptions on some masked/scalar inputs.
Both raw-result modes remain available in the test. The explicit oracle is
independent inline assembly, not relaxed byte/exception equality.

## 60 original SSE, SSE4.2 string, MMX bridge and AVX edge names

The remaining 60 GNU names now have implementations. Of these, 55 register and
immediate forms passed 4,813 distinct ISA/control instantiations and 231,024
full native observations against GCC; 49 under the same Clang spelling passed
4,807 instantiations and 230,736 observations. The six remaining
`si64x` GNU aliases are not published by Clang 19. SSE4.2 implicit/explicit
length strings check all ten condition flag APIs and all 256 mode bytes,
not a hand-written approximation of the comparison state. `_mm_mpsadbw_epu8`
accepts all 256 control encodings, even though only three bits distinguish
meaningful calculations. The other five side-effect APIs passed a separate
native check in all three compilers: 4,352 masked stores across seven-bit-clear
and sign-bit-set bytes, pointer evaluated exactly once, non-temporal store,
protected-address cache hints, and 128 raw bytes of VZEROALL/VZEROUPPER
register state. The latter declare their architectural register clobbers.
The six _mm_hint data selectors are exercised; the two instruction hints are
valid no-ops without an explicitly supported PREFETCHI target on x86-64.

## Audit of the inherited headers

The frozen 33a4848f base declares 679 of the 6,196 names when object-like
GNU aliases are counted. The originals suite uses a sorted manifest, separated
native translation units, aligned memory operands, four MXCSR modes and 12
input patterns per API. It identified seven SSE4.1 helpers incorrectly
hidden behind AVX2, and four CRC32 wrappers unavailable with GCC's standalone
`-mcrc32`. The latter now use AIR's native typed CRC32 builtins. The three
128→256 widening cast APIs compare the defined low 16 bytes only; the two
compilers are entitled to choose different uninitialized upper bytes.
All 679 source spellings then matched GCC 14.2 and Clang 19.1 in 32,592
native observations per reference, including modified memory and MXCSR.
This run uses one valid immediate on inherited immediate APIs; other control
suites enumerate their own specified controls.

## Public controls and upstream consumers

Function-name coverage alone missed a real build failure: unmodified xxHash's
AVX512F code casts a shuffle control to `_MM_PERM_ENUM`. All 256 public enum
values now correspond to the four base-four lane digits. The comparison and
ternary controls, MMX unaligned 64-bit carrier, MXCSR state/mask/DAZ helpers,
SSE rounding and insert/extract/transpose macros are exercised independently
of the instruction-name inventory. Public SSE leaf includes also expose their
generated operations. The hosted `_mm_malloc`/`_mm_free` pair uses the target
allocation family; Linux native allocations are exercised for alignments from
1 through 4096. The Windows CRT branch is not a Windows runtime test.

The auxiliary source-name audit covers `_MM_*`, `_SIDD_*`, `_CMP_*`, public
64/128/256/512-bit vectors and predicate types in the same GCC 14.2 and
Clang 19.1 header families. Exclusions: five private GCC macros which the
headers undefine, the separate MMX-only 16/32-bit one-lane extension types,
and internal vendor builtin/typedef names. The driver supports normal x86-64
SSE2 baseline; this is not support for a 32-bit target or an SSE1-only ABI.

Run the self-contained controls and register-preservation cases with:

```sh
python3 tests/c23/x64_public_intrinsic_controls.py "$PWD/build/aircc" gcc clang
python3 tests/c23/x64_intrinsic_call_clobbers.py "$PWD/build/aircc" gcc clang
```

The latter checks eight XMM, eight YMM, eight ZMM values and eight live opmasks
across generated volatile asm, original native vector arithmetic, and a SysV
call. Its assembly callee destroys all 32 vector registers, all eight mask
registers, and all 1,792 bytes of source. GCC, Clang and AIR at O2 and O3 each
matched the scalar oracle for 118,784 output words, both canaries and MXCSR in
512 trials. This verifies preserved values, not the absence of spill traffic
or a throughput benefit.

For actual unmodified upstream programs, place Git checkouts of xxHash, LZ4,
and zlib in three directories named `xxhash`, `lz4`, `zlib`. The test refuses
a different revision or modified tracked sources. It builds every project C
object and the checked-in exercise with the specified compiler; the system
driver only links the resulting objects.

```sh
python3 tests/c23/x64_intrinsic_upstream.py --sources /path/to/checkouts \
  --air "$PWD/build/aircc" --ref gcc --ref clang
```

Reference/target compilers agree at O2: XXH3 from xxHash e626a72b, in its
scalar/SSE2/AVX2/AVX512F modes, produced `2788fd4f162f10c4` (two iterations)
and `3f0aa8353b4e42ec` (67). LZ4 ebb370ca produced
`1862218 7e9c6cbd748943b3`; zlib 51b7f2ab produced
`1229605 1644020de83693b6`. These are correctness, not performance results.

## Alternate spellings and compiler-specific edges

The final GCC 14.2 inventory includes all 16 predicate-conversion, load, and
store spellings (including names without an `_mm` or `_k` prefix), all 13
legacy `_m_*` SSE aliases in `xmmintrin.h`, and three indented FP16 functions
that an earlier column-zero-only census missed. No original table row was
lost. The FP16 forms already assembled in the 531-form no-execution group.
All new predicate APIs are tested at their own AVX512F, BW, or DQ requirement;
the native mask representation allows ordinary scalar moves without requiring
a gratuitous K-register round trip. The tests cover all 8-/16-bit values and
4,096 deterministic values each at 32/64 bits, with a protected page directly
after the last addressable byte and single evaluation of pointer/value inputs.
The 13 legacy aliases are compared to scalar MMX-sized integer results in
256 cases under GCC, Clang and AIR.

An independent check against Clang 19.1.7's headers found 30 more spellings
outside that GCC header set. Two are 64-bit MMX bridge add/sub operations;
eight are AVX512VL and/andnot aliases; eighteen are AVX512F low-half
conversion, gather/scatter and permutation interfaces. All 28 execute on the
reference host. In particular `_mm512_mask_cvtpd_pslo` merges only the low
eight lanes and zeroes the upper eight; `i32lo` ignores high index lanes.
`_mm_monitor`/`_mm_mwait`, exposed from Clang's SSE3 header, are only
compiled and disassembled; correct execution needs appropriate platform and
OS support, and GCC's separate standalone `-mmwait` driver mode is outside
this scope. Two compiler frontends were tested against the same scalar oracle:

```sh
python3 tests/c23/x64_intrinsic_clang_aliases.py "$PWD/build/aircc" clang
```
