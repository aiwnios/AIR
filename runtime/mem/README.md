# Freestanding memory primitives

The portable baseline is musl's `memcpy`, `memmove`, `memset` and `memcmp`
(MIT, see `COPYRIGHT`), vendored from:

- musl 1.2.5, commit `1b76ff0767d01df72f692806ee5adee13c67ef88`
  (`~/workspace/musl/src/string/`)

The scalar files are unmodified musl logic apart from the include/naming
shims needed to build them freestanding. `_sse2/` is musl's hand-written
x86-64 `memcpy.s`/`memset.s` (same MIT notice, symbols renamed).
`_avx2/` is an original AIR implementation: the owner asked for
Cosmopolitan's ISC routines as the final base, but the Cosmopolitan source
is not present in this offline workspace and could not be fetched, so no
ISC code was copied. glibc and musl were read as behavioural references
only; no glibc source was copied.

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
