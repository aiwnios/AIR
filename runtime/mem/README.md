# Freestanding memory primitives

The portable baseline is musl's `memcpy`, `memmove`, `memset` and `memcmp`
(MIT, see `COPYRIGHT`), vendored from:

- musl 1.2.5, commit `1b76ff0767d01df72f692806ee5adee13c67ef88`
  (`~/workspace/musl/src/string/`)

The scalar files are unmodified musl logic apart from the include/naming
shims needed to build them freestanding. `_sse2/` is musl's hand-written
x86-64 `memcpy.s`/`memset.s` (same MIT notice, symbols renamed).
`_avx2/` is an original AIR implementation: the owner asked for
Cosmopolitan's ISC routines as the final base; the shared move core in
`scalar/cosmo/` derives from that project's `memmove.inc` (see
freestanding/README.md for the source pin and adaptation). glibc and musl
were read as behavioural references for the AVX2 routines only; no glibc
source was copied.

`dispatcher.c` selects a path with `air_cpu_features()`: AVX2 when the CPU
and OS-enabled YMM state are present, then SSE2, then the scalar baseline.
Each ISA file is gated on legal compile-time target features (`__SSE2__`,
plus a `target("avx2")` attribute) and turns into an unavailable stub
otherwise, so `-mno-sse` removes the SIMD paths. Large transfers use
`rep movsb`/`rep stosb` above a 128 KiB threshold.

Consumers link `air_freestanding_mem` and call `air_mem*`; defining
`AIR_FREESTANDING_STD_SYMBOLS` also provides the standard libc spellings for
a no-libc link.

## AIRcc private bulk runtime

`--air-native-bulk-memory-runtime` opts into private, hidden compiler ABI
symbols `__aircc_memcpy_v1`, `__aircc_memmove_v1` and `__aircc_memset_v1` for
explicit non-inline memory builtins of at least `AIR_MEM_BULK_RUNTIME_MIN`
(128 KiB). Dynamic sizes branch before access; zero and smaller sizes
remain in the existing inline implementation. Add `--air-native-bulk-memory`
for target-legal AVX2/AVX512 inline chunks. Pass the runtime option at the
separate link step too; the native driver locates the packaged
`libaircc-native-memory.a` beside aircc or in its libexec directory. This
private archive uses the same dispatcher/kernels and CPU probe as AIR::mem;
it has no standard libc symbol definitions. It is not automatically linked
and does not change ordinary C calls. A no-libc native executable may
explicitly request this private runtime and supply its own entry point.
The strict `--air-freestanding-memory` standard-symbol archive remains a
separate, independently overridable no-CPU-state baseline; compatible
common kernel objects are shared but strict scalar scan semantics remain.


## Explicit streaming-transfer policy

`air_memmove_with_policy` accepts an `AirMemTransferPolicy` (defined in
`air/mem_policy.h`). A nonzero `non_temporal_min` enables the existing
Cosmopolitan streaming-store path only at or above that size, on a legal
SSE2 target and for nonoverlapping ranges. The shared kernel aligns the
streaming stores and fences them before return; rejected transfers use
the existing dispatcher. In particular, overlap retains ordinary
memmove semantics regardless of the threshold.

For a workload that will not immediately reread the destination,
`air_cpu_l3_bytes()/2` is a possible empirical threshold. The query
reads the current core's deterministic unified L3 descriptor (or zero
when unavailable); aggregate cache size or a process-global cached
value is not used. Pass zero when cache geometry or reuse is unknown.
The caller owns policy selection. Regular `air_memcpy`/`air_memmove`,
AIRcc's existing private v1 ABI, and the strict standard-symbol archive
retain their original policy. No changes to ordinary compiler options,
CPU-feature state, default transfer thresholds, or standard symbols are
needed.
