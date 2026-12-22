# Volatile scalar memory in AIR

Native C23 x86-64 lowering carries the lvalue qualifier into AIR as
`AIR_MEM_VOLATILE` on an `AIR_LOAD` or `AIR_STORE`. It is independent of
the byte width, sign-extension bit and floating access bit. A dynamic
access must execute exactly once, at its declared width. Repeated reads
(including discarded results) are observable, even from a private frame.

An admitted volatile access is a compiler scheduling boundary. AIR may not
merge it, widen it, move another memory access or a trap across it, or
replace it with a register home. Reload forwarding clears its cached facts;
the x86 frame-home pass excludes overlapped words and the RISC frame-home
pass declines a function containing volatile accesses; frame SSA, frame LICM,
leaf-template inlining and vector-loop matching reject transformations that
would remove, promote or speculate access. This is **not** an atomic op,
CPU fence or claim of stronger cross-thread ordering.

A volatile C access does not expose a compiler-owned `AirVar`. AIR may
still propagate facts about unrelated virtual slots and optimize pure code
before and after the access. The C23 adapter admits this for scalar
1/2/4/8-byte loads and stores (and pure RHS casts which keep the lvalue
qualifier). It preserves the pre-existing restrictions on legacy scalar
promotion, frame proof, opaque asm, atomic operations, volatile wide or
aggregate accesses, segmented access and native debug/unwind. Existing
specialized lowering for those access kinds is unchanged. The C frontend
diagnoses whole reads or stores of a volatile-qualified struct or union rather
than using ordinary aggregate copying or discarding an observable load. This
does not reject scalar members of such an object, its address, or unevaluated
uses such as `sizeof`. The private C23 byte-copy rewrite still declines
volatile scalar memory.

This is an in-memory AIR contract implemented by the SysV and Win64 x86-64
emitters and by AArch64, RV64 and s390x. These three emitters use one scalar
memory instruction per marked operation. AArch64/RV64 optional
ADD-to-immediate and AArch64 ADD-to-register-index folds still decline marked
accesses; ordinary frame displacement encoding is permitted without frame-home
substitution. s390x uses the same width- and sign-aware big-endian scalar
encodings as ordinary native accesses.
This adds no C23 cross-target frontend or guest assembler support.

The non-x86 native regression decodes actual AIR machine bytes in freestanding
ELF binaries, then executes the same bytes under AArch64, RV64 and s390x Linux QEMU. It covers byte/halfword/word/
quadword widths, F32/F64 payloads, sign extension, explicit and computed
addresses, frame homes, and ordering around AIR's division opcode in FAST
and AOT scheduling. A compiler-owned slot still folds to a constant in the
same block as live volatile operations. No hardware fencing is added.

The optional native E2K backend preserves this marker by default when
`AIR_ENABLE_E2K_BACKEND=ON`; `AIR_EXPERIMENTAL_E2K_VOLATILE=OFF` restores
explicit rejection. The E2K backend as a whole remains off by default. Its post-allocation
packet scheduler orders the marked access against every memory operation and
potential division trap without blocking independent pure arithmetic or issuing
a hardware fence. Marked accesses cannot use speculative issue or predication.
For marked paths, frame SSA and optional loop cloning decline the function,
and hardware-loop or if-conversion candidates containing the access decline.
The existing E2K live runner verifies the emitted packets and results in
elbrus-v3 and elbrus-v5 QEMU, not on physical hardware.

Other machine and virtual targets reject the marker rather than dropping it.

## Text interchange

For a portable-to-the-supported-native-targets AIR text file, put the
explicit `air 3.1` header before `fn`. Named operations spell the
qualifier as `ld.volatile.TYPE` and `st.volatile.TYPE`. A volatile load's
destination can be `_` to discard the value without discarding the access.
Numbered compatibility records and the `ir.load`/`ir.store` register
escapes use the numeric `AIR_MEM_VOLATILE` AUX bit (64), in addition to
width, sign-extension and floating flags.

Headerless input and `air 3` keep their existing behavior and reject
that marker. Older readers reject the **new header**, so they never
silently read the same artifact as unmarked memory. Do not remove the
header to make an older reader accept the file. A native IR producer can
use `air_text_version_header` for the version line and
`air_text_format_memory_record` for each already-numbered scalar memory
record. The formatter refuses to emit a volatile record for AIR 3 and
does not write truncated output or infer a header. The caller still writes
the signature, block boundaries, other values and backend metadata; neither
this API nor `airc` is a general textual exporter of native IR.
CIR retains the C qualifier in its own existing format.

AIRBC 1.0, 1.1 and 1.2 do not transport native volatile accesses. Profile 2
uses private bounded guest offsets and plain widths, not native pointers
or native/MMIO effects. Its decoder rejects the native AUX marker when
injected into a record. Profiles 1 and 3 do not admit scalar memory.

### Virtual backends

Neither WebAssembly nor JVM emission defines an exact-width, exact-once
volatile access ABI. Wasm ordinary linear-memory instructions permit
unobservable accesses to disappear during engine optimization. Substituting
Wasm atomics would change the ordering and natural-alignment requirements,
and can change which memory/embedding profiles are usable. The standard,
AUX, JIT, and late-bundle emitters reject the marker before optimizing AIR.

JVM standalone, unsafe, and all module entry points reject the marker before
selecting helpers or emitting a class. Current native and checked memory
providers expose plain typed helpers; some unaligned paths are byte sequences,
and an ordinary frame home may be promoted to a Java local. Java volatile
or synchronized operations are not a substitute for the AIR width and ordering
contract. This does not disable ordinary scalar loads/stores on the profiles
that already support them, or change AIRBC's rejection of the marker.
