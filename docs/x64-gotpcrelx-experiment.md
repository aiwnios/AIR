# Native C ELF GOT address loads (opt-in)

`AIR_EXPERIMENTAL_C_GOTPCRELX=1` selects a real relaxable ELF GOT load
for eligible native x86-64 PIC symbol addresses. Default and explicit
`=0` retain the old pointer-cell representation. Static, hidden and
internal definitions retain their existing direct PC-relative address
path. Undefined weak references keep interposition/null semantics, and
TLS relocations are not changed. The experiment excludes non-PIC,
non-x64, fast schedule (including -O0), alternate MS ABI, LTO, source-file assembly and placement
verification paths.

Previously, a preemptible address generated a TU-local
`.data.rel.ro.local` pointer cell with `R_X86_64_64` and two instructions
to obtain its contents. A zero-addend address may instead use one
REX.W MOV from the GOT, with `R_X86_64_REX_GOTPCRELX` on the disp32
field and relocation addend -4. The linker alone decides whether to
keep the GOT reference or relax the operation to LEA (PIE) or an
immediate (non-PIE). Offset computations remain ordinary AIR
operations after the address load. The native relocation identity is
tagged on AIR_X64_ABS_ADDR32, excluded from rematerialization and
ordinary literal reasoning; the existing relocation stream carries the
new kind. No plaintext assembly parsing is added to the integrated
object path.

## Initial isolated evidence against d914bbdc

CPython source 3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3, same archived
201 object compile commands with original -O3 -g -fno-omit-frame-pointer
flags, unchanged workload source. Host GCC 16.2.1 baseline and
AIR d914bbdc, 3 randomized A/AA/B/GCC rotations pinned CPU6, sibling7 max
3.45% active. Exact outputs. B/A medians:

| Workload | Retired instructions | Cycles | A/A instructions |
| --- | ---: | ---: | ---: |
| Richards | -0.776% | -2.408% | +0.004% |
| DeltaBlue | -0.588% | -1.086% | +0.002% |
| nbody | -1.258% | +0.252% | approximately 0% |

Nbody cycles are within A/A variation; no speedup claimed there.
All nine matched retired-instruction pairs improve. Exact ELF .text
4,299,913→4,259,251 bytes (-40,662); .data.rel.ro -16,320 bytes.
201 objects: 2,083→47 R_X86_64_64 relocations in .rela.data.rel.ro.local,
0→14,351 R_X86_64_REX_GOTPCRELX. Example _Py_NewReference uses a directly
relaxed LEA to _PyRuntime in the executable, replacing LEA to private
cell plus a load. The remaining aggregate offset is separate.

The CPython regression tested 21 modules: 1,639 tests, 31 expected
skips, success. Focused test `tests/c23/x64_gotpcrelx.py` covers
O2/O3/aggressive, debug and non-debug, integrated and external assembler,
PIC/PIE/non-PIC. It tests PIE, fixed executables, preempted DSO symbols,
address identity and nonzero source element offsets, undefined weak
data/function references, static and hidden addresses, and TLS.
Default/veto and non-PIC equality retain old behavior. This is an
experimental opt-in, not a claim of a universal speedup or a policy
change.
