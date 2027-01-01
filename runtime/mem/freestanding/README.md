# AIRcc freestanding memory/string ABI

`--air-freestanding-memory` selects a native Linux x86-64 SysV **userspace** support profile. It does not provide an entry point, filesystem, heap, stdio or other libc facilities. For a program with its own `_start`:

```sh
aircc -O2 -ffreestanding -fno-builtin --air-freestanding-memory -c program.c -o program.o
aircc -ffreestanding --air-freestanding-memory -nostdlib -static -no-pie \
  -Wl,-e,_start start.o program.o -o program
nm -u program
readelf -l program
```

The driver locates `libaircc-memory.a` beside the build-tree executable or in its installed libexec directory. This is an explicitly requested archive; plain `-ffreestanding` or `-nostdlib` does **not** link it automatically. The archive alone can instead be named at the end of another link command. Its standard symbols live in separate members; an application object can supply any individual implementation. Default builds, explicit builtin recognition under `-fno-builtin`, and ordinary C calls are unchanged. Link all of the application's own objects before the archive. No process-wide CPU-feature or cache-size state, OS services, hosted libraries or startup files are needed by the supplied implementations.

| Operation | Source/runtime in this profile |
|---|---|
| memcpy, memmove | Standard ABI wrappers around AIR’s existing adapted Cosmopolitan move core. For small sizes it snapshots the needed source lanes before writing. Larger moves choose direction according to source/destination order. |
| memset, memcmp | Shared existing SSE2 assembly fill and 16-byte SSE2 first-difference compare (common objects with AIR::mem). No load or store crosses either finite range. Comparison is of unsigned bytes; only the sign is specified. |
| strlen, memchr, strcmp, strncmp | Strict scalar implementations (strcmp/strncmp share AIR::mem scalar objects). No assumption of readable bytes after a terminator. `memchr` returns the first matching byte or null. |
| strcasecmp, strncasecmp, strstr, other libc APIs | Not supplied by this archive. |

Dynamic explicit builtins now make actual out-of-line ABI calls in this profile. Constant-size memcpy and constant-byte memset which already had native exact-width lowering retain it. Zero-size constant operations evaluate arguments but access no memory; guaranteed-inline builtins do not become ABI calls. `__builtin_strlen` on a string literal can still fold, and explicit string comparison uses its existing standard symbol. Independently, the native frontend's generated aggregate copy larger than 128 bytes can name `memmove`, also satisfied by this archive. This is distinct from a new optimization rule for ordinary user calls. `--air-fixed-memory-builtins` is a separate optional policy for extra constant cases; it is not needed to use the runtime.

The target guarantee is baseline amd64 SSE2, no AVX or dynamic dispatch requirement. Not for kernel/general-registers-only code, AArch64, E2K, or a Wasm bootstrap merely because the build host implements SSE2. The archive uses separate namespaced code and standard wrappers, not the broader host `AIR::mem` dispatcher with CPU detection and optional high-ISA paths.

## Provenance

Reference: [Cosmopolitan libc at fba7f841ce2824a971b21ce73aeda266357dd53e](https://github.com/jart/cosmopolitan/tree/fba7f841ce2824a971b21ce73aeda266357dd53e/libc/intrin). Per-file permissive ISC-style notices are preserved in the relevant files. `../scalar/cosmo/memmove.inc` derives from that pin (original SHA256 `c34896e166b387cb78ec66772ba8505adcadf5f4f0b5cb05b8b1b47d70816000`); the accompanying adapter contains Justine Alexandra Roberts Tunney's 2021 notice. AIR passes explicit streaming eligibility to the shared core and uses an address-order comparison and compiler memory barrier at the streaming fence. The strict ABI never requests streaming. `memset.c` (2021) and `memcmp.c` (2025) adapt the exact-size and SSE2 mismatch techniques from their respective upstream files. The upstream libc dispatcher, APE, AVX profiles, cache-size heuristics and align-down unbounded strlen were not imported.

Tests: `air_c23_freestanding_memory_runtime` compares a separately linked host libc process to actual no-libc Linux ELF outputs. It checks ordinary symbols separately from runtime-mode explicit builtins, the undefined object symbols before static link, clean final executable, byte digest, and user replacement of a single routine. The dedicated fixed-size test separately covers source arguments and compile-time transfers.

The separate opt-in private bulk runtime described in ../README.md does not change this baseline profile.
