# AIR to JVM bytecode

AIR is the backend, not a HolyC parser. A frontend supplies typed AIR
functions, control flow, call signatures, and any explicit import bindings.
The JVM backend encodes a classfile with public static methods. It does not
invoke `javac`, allocate native executable memory, or decide when HotSpot
will JIT the methods.

## The two emitters

| Entry point | Where it runs | What it does |
|---|---|---|
| `airc emit jvm` or `air_compile_jvm_*` | C tool or embedding process | Emits JVM class bytes. The CLI has a scalar-only default and an explicit `jvm-unsafe` profile. The C module APIs accept typed methods and explicit links. |
| `air.runtime.AirWordClass` | Inside a running JVM | Emits typed word and F64 methods using the JDK 24 Class-File API. The embedder can define the result and supply exact method handles and a guest-memory binding. |

The C emitter uses locals and the operand stack, not a native register
allocator. Integer parameters travel as JVM `long` (`J`), while F32 and F64
use `float` and `double`. Signedness and narrow widths are encoded by the
operations. A `J` descriptor cannot distinguish a guest pointer from an
ordinary 64-bit integer; the frontend and embedder own the original types,
record layouts, and lifetimes.

The recent emitter work reduces typed-load/store overhead, folds predicates
used only by branches, and outlines eligible blocks with virtual-local and
switch-edge liveness. A class can contain several generated methods. The JVM
classfile limit is **65,535 bytes of code per method**, not per class. Valid
methods can still be too large for a particular HotSpot optimization policy.
Outlining is not a guarantee that every function will be JIT-compiled.

## Memory and calls

- **Scalar CLI mode:** `airc emit jvm` requires no memory runtime.
- **Checked module mode:** `air_compile_jvm_module_checked` in
  [`include/air/jvm.h`](../include/air/jvm.h) emits typed loads, stores, and
  frame operations against an exact, embedding-supplied Java class. That
  class implements the bounds/ownership policy. The emitter does not
  fall back to raw `NativeMemory` for these operations.
- **Raw native-memory mode:** `airc emit jvm-unsafe` uses the shipped Java
  `NativeMemory` helper. `sun.misc.Unsafe` is a dependency of this profile.
  The caller owns raw pointers and must keep them valid; using an invalid
  address may crash or corrupt the JVM. Bounded private frames are separate.
- **Calls:** Module calls resolve by index to a local method or a declared
  Java import with an exact signature. The runtime emitter can receive
  typed method handles as class data. The optional
  [native-call bridge](jvm-native-calls.md) is a separate profile for
  registered, fixed-signature functions in the same Java process.

## Where Aiwnios fits

Aiwnios's build adds an AIR classfile sink to its existing HolyC `Cmp`
compilation. The build obtains real functions and call edges from the
compiler, then packages the emitted bytes and export manifests. During a
live session, Aiwnios lowers commands to the in-JVM emitter, defines the
classes, and invokes their methods. The scheduler, mounted guest drives,
desktop, audio, boot data, and typed pointer-graph implementation are
**Aiwnios code**, not AIR. AIR supplies the checked-memory ABI and emitter;
it has no knowledge of `CTask`, DolDoc, fields in a user record, or the host's
device policies. Publishing this repository alone does not publish an
Aiwnios image or make it self-hosting.

## Current limits

- Checked C modules currently exclude native segment accesses, arbitrary
  indirect calls, packed varargs, atomics, bulk memory operations, and
  global/address/blob providers. Other profiles cover selected operations;
  do not infer support in one profile from another.
- A pointer's type and JVM carrier do not prove that the pointed-to record
  is live. Pointer graphs and pointer-return lifetimes need a host contract.
- The in-JVM backend is a bounded AIR profile, not a general dynamic native
  linker. See [the runtime emitter reference](jvm-runtime-emitter.md) for
  the exact supported carriers and memory/import call shapes.
- The standalone emitter writes classes, not an application `main` or a
  Java distribution. Full HCRT coverage and rebuilding Aiwnios on JVM
  without an offline seed are work in the embedding repository.
- The experimental per-thread native-frame slab is not included in this branch.

## Quick check

Run the repository's smoke tests with a JDK on PATH. The complete suite
also exercises the non-JVM targets:

```sh
cmake -S . -B /tmp/air-build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/air-build -j
ctest --test-dir /tmp/air-build --output-on-failure
out=$(mktemp -d)
/tmp/air-build/airc emit jvm examples/sum.air "$out/Sum.class"
javap -classpath "$out" -s -c Sum
```
