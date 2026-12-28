# What Assemblair assembles for AIRcc's x86 headers

The x86 intrinsic headers added by `8bd14422` expand many public names to
the same instruction or a small sequence. Test both levels separately:
matching assembler bytes does not prove that the compiler mapped a C type,
ABI lane, memory clobber or immediate to that instruction correctly.

## Implementation and scope

* Both the standalone AT&T and HolyC-style statement parsers and the full
  GNU-syntax integrated assembler use the native x64 encoder. The descriptor
  matcher in `tools/assemblair/x64_header_forms.inc` validates each operand's
  actual register class/width, memory alternative, masking/zeroing and embedded
  rounding; an XMM destination does **not** imply a 128-bit source. Legacy,
  VEX and EVEX fields all go through the existing ModR/M, SIB and fixup writer.
  Keep a legal shorter AVX encoding where an older sparse table offered only
  the AVX-512 encoding. Opmask-to-mask, GPR and memory transfers have separate
  shapes. VSIB carries the index width; EVEX V′ supplies its high index bit.
* Full GNU IAS supports a forward symbolic signed disp32 in a based memory
  operand, e.g. `stmxcsr .Lframe(%rbp); .set .Lframe,-8`. Don't compress a
  symbolic EVEX addend into disp8*N. RIP-relative references use PC-relative
  bias through the end of the instruction including any trailing immediate.
* No external assembler, LLVM, iced-x86 or Python dependency at runtime.
  The checked-in C initializer is generated **offline** from the iced-x86
  1.21.0 architectural metadata (MIT; see `specs/iced-x86/LICENSE.txt`).
  To regenerate: in a separate Python environment install that exact version,
  run `python tools/assemblair/gen_x64_header_rows.py`; use `--check` to
  verify the snapshot. GNU spelling aliases are encoded explicitly; in
  particular FP16X `vcvtph2psx` is not F16C `vcvtph2ps` with a size suffix.
* Instruction coverage is driven by current public headers, not a claim to
  implement every x86 ISA, addressing syntax, or AVX10/APX extension.
  A register placement unsupported by the architectural descriptor is
  rejected, not substituted with a newer extension or an external assembler.
  The compiler still owns feature admission; the assembler checks encoding
  legality, it does not check the current CPU's run-time feature flags.
  HolyC-style text parser coverage is not a claim that HCRT's compiler routes
  each inline block through this parser or supports AIRcc C header types.

## Target boundary

In the ELF integrated assembler, `IasTarget` selects the ISA once. The
registry includes the instruction handler, ELF machine/flags, absolute
relocation by width, and optional fixup/relaxation callbacks. x64 alone
consumes LOCK and relaxes its variable-width branches. AArch64 and RV64
route through independent word encoders and fixup callbacks. Section layout,
labels, expression data, symbol resolution, and ELF output stay shared.
Relocation numbers are scoped to their machine: R_RISCV_64 and R_X86_64_PC32
both have number 2, but resolving a local absolute pointer into an RV code
section must preserve its relocation. A reserved selector is an error.

This is an internal registry, not a public plug-in ABI. RV relaxation and
paired PC-relative directives, CFI and some directive/relocation rules still
have target-specific branches; standalone E2K and s390x adapters have **not**
become ELF integrated-assembler targets.

## Reproducing the coverage

```sh
cmake -S tools/assemblair -B build-assemblair -G Ninja
cmake --build build-assemblair
cmake -S . -B build-c23 -G Ninja -DAIR_BUILD_C23=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-c23 --target aircc
python tools/assemblair/header_census.py --check --assemblair build-assemblair/assemblair \
    --aircc build-c23/aircc --llvm-mc llvm-mc --report census.tsv
```

The audit reconstructs literal inline-asm operands from C constraints and
visible vector declarations, then checks every unique instruction at a fixed
placement against GNU as. It also compares bulk .text against LLVM,
standalone raw AT&T, standalone raw HolyC-style, full IAS ELF, and AIRcc
with explicitly forced IAS and disabled external assembler. On the header set
at `f602cd64`, 7,858 distinct placements, 1,065 mnemonics, and 5,323 enclosing
macro/file labels matched exactly with none rejected or excluded. At that
same input, the old IAS had 2,117 exact matches, 5,727 unimplemented, and
14 alternate or discrepant bytes. These counts do not measure unique public
intrinsics or CPU execution. `test_mask_registers.py` separately covers
4,633 k-register placements, invalid mixes, relocation fields and a native
65,536-value complement check on AVX-512F machines.

For actual C wrappers, pass an explicit driver wrapper that executes
`aircc -fintegrated-as --air-as=/bin/false "$@"` to
`tests/c23/x64_intrinsic_form_oracle.py --air ... --ref gcc`. This separately
tests raw result buffers and MXCSR, including cases with denormals/NaNs and
unaligned outputs. A compile-only run on a target family lacking the CPU
feature does **not** establish runtime parity for that family.

## Local evidence and boundaries

The following results are for the implementation on top of `f602cd64`, on a
Ryzen 7 7745HX (not an AVX512FP16 execution host):

* The entire header-derived `.text` stream has SHA-256
  `4147142e779ac25f8e842f08e6b81c044af1732c3f7dd575f0e7772894cc06ae`
  with GNU as, LLVM MC and the four native paths listed above.
  The high-register fixture in `test_mask_registers.py` additionally checks
  EVEX destination/source/index bits, VSIB gathers/scatters, FP16 complex
  arithmetic, compressed disp8*N and uncompressible displacements. In a
  separate register-placement probe every GNU-legal low-extension form
  matched (7,855/7,855). Each of two upper-register probes matched
  7,296/7,297 GNU-legal forms. The remaining `vmpsadbw ymm17+` requires
  a newer EVEX ISA than the AVX2 header, and is expressly outside scope.
* Forced IAS produced 2,715/2,715 native vector C wrappers matching GCC's
  raw output and MXCSR (130,320 observations). The 531 vector FP16 forms
  assembled only. These numbers refer to the specific C form oracle, not
  independent execution of every public header name.
* The SysV/aggregate ABI stress matrix passed 264/264. Native bootstrap
  compiled all 56 C translation units at each of the three stages; all 59
  stage-2/stage-3 artifact digests matched. The resulting stage-3 driver
  passed all 11 pinned project gates, including SQLite result checks and
  TinyCC's upstream `make test`. Bootstrap and that upstream test use the
  supported default driver path; the forced-IAS oracle above specifically
  disables fallback.
* GCC's own raw FP horizontal-reduction order differs on NaN payloads or
  flags for ten scalar wrappers, as documented in
  [the intrinsic census](C23_X86_INTRINSIC_CENSUS.md). Using GAS instead of
  IAS gave exactly the same ten mismatches on the same inputs. Do not count
  this as a new IAS difference or describe the raw GCC scalar oracle as green.
