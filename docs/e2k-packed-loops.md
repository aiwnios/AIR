# E8C2 packed arithmetic and hard unroll trial

This backend experiment requires both AIR_EXPERIMENTAL_E2K_PACKED=ON and
AIR_EXPERIMENTAL_E2K_UNROLL=ON. Both default off. The Aiwnios runtime knob
AIWN_E2K_UNROLL=hard2, hard4, hard8, hard16 or hard32 applies only to AOT
when running on Aiwnios; it is not read by AIR.
The older exact2/exact4 and the original AIR API 2/4 policies retain their
semantics. No kernel authorizes automatic higher factors by name.

Hard mode has a fixed 1,536 cloned-value limit solely as an allocation and
code-growth limit. There is no profitability estimate before applying the
requested factor. A verified unsigned word distance under the source compare
guards complete groups, retaining the original scalar CFG for the tail.
Only a separate pre-test loop can consume exactly the remaining count
without a final scalar body. Body-first loops keep the mandatory scalar
iteration, including a false original comparison. Multiple loop entries,
indirect/source labels, unsupported effects, calls/safepoints inside the
body, other increments and unresolved frame-bound aliases are excluded.
The new experimental IDs explicitly encode the factor and are not legacy
exact modes.

## Packed operations and ownership

AIR_V128_ARITH_MEM has 16 byte / 8 halfword / 4 word / 2 doubleword lanes.
It snapshots **both** 16-byte source spans before writing any destination
byte, including when spans overlap. It returns the scalar destination
address. Lane add/subtraction is modulo 2⁸/2¹⁶/2³²/2⁶⁴, with no cross-lane
carry, floating-point or saturation. Ordinary doubleword accesses plus
QPPACKDL/QPSWITCHD handle unaligned input/output. LDQP/STQP require an
explicit three-address alignment promise. Loop snapshots with potentially
aliasing destinations retain the memory read/write dependency between
iterations; a bank of extra scratch registers cannot bypass it.

An embedding AIR producer must explicitly request AIR_FEATURE_E2K_QP
(the experimental text declaration is "feature e2k-qp"). Arithmetic
operations use only ALC0/3; quad loads use 0/2/3/5 and stores 2/5.
QPPACKDL/QPSWITCHD use 0/1/3/4. The v5 encoder/decoder share the exact
0x02c0 extension and place explicit ALES2/5 before CS1, as independently
assembled by MCST gas. The official SDK LCC 1.29.16 builtin listings and
real assembly are separate oracles. QP high halves alias the same numbered
GPR token; Uf displays quad widths on all three operands. The scheduler
accounts for the QPPACKDL transfer and only admits QP instructions with
iset ≥5.

**Physical window constraint:** an emitter function with actual live
packed instructions must own an **NFX=0, DBL=1** guest window. Independent
physical testing observed high-half loss with NFX=1 even in a zero-call
control. A 64-bit store cannot preserve a quad register. All current
packed scratch lives and dies inside one bounded scheduler region and
exposes no high-half value to a callback, FFI transition, safepoint,
unroll boundary, or return. A certified private-window descriptor is not
silently altered. Scalar-only functions retain their NFX=1 policy.
Supporting values live across an opaque boundary would require a
separate full-width save/restore design.

The optional Aiwnios AIWN_E2K_PACKED=1 source arm is AOT-only on a compiler
target that advertises iset ≥5. AIWN_E2K_PACKED is an Aiwnios runtime knob;
AIR itself does not read it. It does not depend on the hard-unroll
selection. It applies the existing bounded frame-span proof to modular
integer ADD/SUB, plus a no-escape check on every direct/derived frame
address. The writable span may be identical to one input or disjoint;
partial overlap, unknown pointers, calls, observable effects and escaped
labels stay scalar. Exact 16-byte phase is derived from the validated
16-byte guest SP/frame layout and all three relative displacements.
Unaligned proved local spans use the ordinary unaligned snapshot lowering.
A requested debugger block map disables automatic CFG widening rather
than returning stale original block positions. No guest source pointer,
name, or runtime profiling score is an alignment or alias proof.

Technical references: [MCST Chapter 6, scheduling and software
pipelining](https://www.mcst.ru/doc/elbrus_prog/html/chapter6.html);
[MCST Chapter 4, ALU classes](https://www.mcst.ru/doc/elbrus_prog/html/chapter4.html);
[OpenE2K/relcc2 ISA notes](https://github.com/OpenE2K/relcc2/tree/master/spec);
[e2k-ports SDK usage and fixture styles](https://github.com/ilyakurdyukov/e2k-ports);
[primary documents index](https://github.com/nrdmn/elbrus-docs).
Chapter 6 distinguishes making independent ALU work available by unrolling
from actually scheduling it, and from breaking true loop recurrences.
The trial treats these as separate measurements.

## Native NFX=0 result, with matched SWAR controls

Native E8C2 v5, LCC 1.29.16, CPU 31. Frozen test ELF
e29a6574e6ea743a6880b790a78b5dfe9f1f2fa88360046abd5cbaee94cde386
passed 338 images and 7,970 guest value/buffer oracles. The oracle checks
full mutated buffers, overlapping spans across packs, signed lane bit
patterns, all lane widths/add/sub, zero, short and nonmultiple tails.
Timed add has 3,024 exact pairs: two access forms, 1-/4-byte lanes, six
factors, three scratch-bank counts, six lengths and seven pairs per cell.
The fixed SWAR comparison implements the same complete-source snapshot.

At 2,048 byte-lane vectors, the aligned, one-bank **hard2** median improved
**7.11%** against equally unrolled SWAR (44,367 to 41,211 ticks), or
**23.08%** against scalar factor0 (53,576 ticks). The observed hard2
cell maxima were 44,395 and 41,211 ticks. At 1/4/16/256 vectors, hard2
with packed arithmetic was +2.45/+2.03/+7.13/+7.65% slower against the
matched factor. The tested crossover therefore lies above 256 and no
later than 2,048 vectors. Against scalar factor0, the short 1/4/16 values
were still +14.68/+8.28/+4.45%; factor0 JIT compilation was 91.9 µs
vs 148.2 µs for hard2 packed, despite hard2 packed compiling 39.73%
faster than hard2 SWAR (245.9 µs).

Aligned hard4/8/16/32 were 3.48 to 4.60% slower than their equal factors
at 2,048 vectors, also above the hard2 packed median. Unaligned factor0
was a long-run tie; unaligned hard2 through hard32 lost 11.51 to 27.26%
against equal factors at 2,048. Observed maxima were nonworse in only
150/432 cells. The largest observed max regression was aligned hard32,
one bank, 256 four-byte-lane vectors, 4,392.75 to 7,667.625 ticks. This
seven-pair fixture does not establish a general p100 or application win.

| Packed control, one bank | Code bytes | Packets | ALS | Static QP ALC0/3 | WD words | Spills |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Aligned factor0 | 208 | 16 | 19 | 1/0 | 26 | 0 |
| Aligned hard2 | 568 | 42 | 53 | 2/1 | 26 | 0 |
| Aligned hard32 | 3,472 | 194 | 385 | 32/1 | 26 | 0 |
| Unaligned hard32 | 4,304 | 264 | 583 | 32/1 | 26 | 0 |

One/two/four scratch banks with the same workload reserved 26/30/38 words
but did not repeatedly improve throughput. No SSA spills were emitted in
these cells. The 32/1 ALC split is measured static occupancy, not proof of
sustained dual issue. Critical memory edges, code growth and instruction
fetch remain plausible constraints; this is not a cache-counter claim.

The original NFX=1 matrix passed 146 images and 1,442 guest comparisons,
and produced virtually the same aligned hard2 winner (44,369 to 41,221,
−7.10% matched). It remains a historical control, not a viable mode.
The independent depth-zero page-touch control kept 512/512 upper lanes
with NFX=0, but lost 48/128 with NFX=1 when a scalar store caused one
minor fault between QP load/store. This happened both with and without
SETBN; warmed pages and the no-intervening-store controls retained the
upper lanes. Call-free QP alone does not make NFX=1 safe.

### Reproduce

From the AIR checkout, use the v5 C/assembler toolchain and native Linux
gateway; pin an isolated physical E8C2 core. Run correctness, then
benchmark, then reduce the complete CSV. QEMU is a correctness runner
only. Substitute the corresponding core if CPU 31 is unavailable.

```sh
cmake -S . -B /tmp/air-qp -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAIR_BUILD_TESTS=ON -DAIR_ENABLE_E2K_BACKEND=ON \
  -DAIR_EXPERIMENTAL_E2K_UNROLL=ON -DAIR_EXPERIMENTAL_E2K_PACKED=ON
cmake --build /tmp/air-qp --target test_e2k_packed
taskset -c 31 /tmp/air-qp/test_e2k_packed
taskset -c 31 /tmp/air-qp/test_e2k_packed --bench >packed-nfx0.csv
python3 tools/e2k_retbench/packed-summary.py packed-nfx0.csv
```

Each group retains observed maxima. Compare at the same factor first
rather than attributing scalar unroll improvements to packed arithmetic.
Compare factor0 separately to decide whether additional compile cost pays.

## Real AOT census

Fixed-RX replay of 1,668 typed HolyC inputs, policy off hash
4ee67ff279839fb1: hard factors selected only Bcd2Bin and RedSeaISO9660
in this captured corpus; GrHLine/GrVLine and other hot raster inputs were
unchanged. These are structural hits, not repeated runtime entry counts.
Across both functions the additional emitted bytes were
1,168/1,744/2,912/5,200/10,080 for 2/4/8/16/32. The matched WD remained 20;
Bcd2Bin had no SSA spills and RedSeaISO9660 retained its original 10
reload/5 store counts. The latter's 32 static calls reside outside the
proved loop; no call or safepoint was duplicated. No dynamic benefit
or FPS gain follows from this census.
