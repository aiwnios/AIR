# JVM-resident I64 and F64 AIR emission

`air.runtime.AirWordClass` emits and loads no compiler library. It accepts
block-local AIR values, mutable virtual variables, and control-flow exits,
and builds a Java class with the JDK 24 Class-File API. The caller chooses when
and where to define the returned bytes. It does not import an Aiwnios parser,
parse source, or constant-fold the source on the caller's behalf.

This is a small in-JVM backend profile. It supports signed i64 arithmetic
and comparisons, bit operations, virtual variables, scalar arguments, and
return or branch exits. It is not a replacement for AIR's full C JVM writer:
native external calls and module relocations are not part of this interface.

```sh
javac --release 24 -d /tmp/air-word-classes \
  runtime/java24/air/runtime/AirWordClass.java tests/JvmWordClassOracle.java
java -Xverify:all --illegal-native-access=deny -cp /tmp/air-word-classes JvmWordClassOracle
```

With the AIR CMake test configuration, run `ctest -R '^air_jvm_word_class$'`
to check the emitter and predicate oracles on JDK 24 or newer. The Bazel
equivalent is the manual target `//compiler:air_jvm_word_class_test`.

Use `emitModule` for several linked methods. AIR call records refer to
functions by index in the supplied method table and to arguments by
block-local SSA id; the emitter checks target and arity before encoding
an `invokestatic`. Neither the JVM nor a native symbol table participates
in resolving those links.

To emit `LOAD` and `STORE`, opt in by passing an embedding-provided
`ClassDesc` to `emitModule`. Its public static `load(long,int):long` and
`store(long,long,int):void` methods implement the chosen guest memory model,
including bounds/lifetime checks. A memory operation without a binding is an
emission error. Its immediate encodes 1, 2, 4 or 8 bytes, plus optional bit
0x10 to request a signed load; stores take an address and bits and publish no
SSA result. No native pointer access is intrinsic to emitted classes.

For explicitly bound JVM function imports, supply an owner `ClassDesc` and
the import slots (function signatures with no bodies) to `emitModule`.
Define the result with `Lookup.defineHiddenClassWithClassData`, passing a
list of exact `MethodHandle`s in the same order as the import slots. The
generated caller loads its handle from per-class constant data and uses
`invokeExact`; imported slots do not introduce new exported Java methods.
The embedder must validate the handles' exact types against the supplied
signatures before publication. No process-wide registry or native lookup
is created.

An embedding may also supply a concrete read-binding class and the number
of such bindings. Append the binding objects after the call imports in
class data. `LINKED_READ` and `LINKED_FREAD` index these bindings and use
typed calls to `readWord():long` or `readDouble():double`. They do not use
function-table entries, and executing one must reread the source. It is
the embedding's responsibility to validate the original relocation, width,
scope and lifetime before using a binding; the emitter does not make
arbitrary pointers eligible or assume reads are pure or immutable.

A `Function` optionally carries distinct `I64` or `F64` result, argument,
and local types. Calls use the resulting Java `long`/`double` descriptor,
including exact imported MethodHandles. The emitter validates operand,
local, argument and result types; use `I2F`/`F2I` for numeric conversions.
F64 results retain their type in locals and in SSA slots. The ordered
comparison operations return I64 predicates, with NaN satisfying only
`FNE`. `F2I` truncates and saturates like Java `d2l`, with NaN becoming
zero. If a block's last value is a comparison or `ZERO` and its only
consumer is that block's `JZ` or `JNZ`, the emitter branches directly on
the JVM comparison result. Predicates used as values still produce I64
0 or 1. This removes a redundant conditional, not the actual program
branch; HotSpot can still deoptimize at the latter.

`FLOAD` and `FSTORE` use the memory binding's public static
`loadF64(long):double` and `storeF64(long,double):void`. The immediate
must be 8 (bytes); the address operand is I64, and the loaded or stored
value is F64. This keeps F64 memory arithmetic typed all the way through
the emitted bytecode and lets the embedding apply the same bounds/lifetime
policy as word loads and stores.

Narrow integers can use a Java `long` carrier with explicitly requested
`SEXT` and `ZEXT` from 1, 2, or 4 bytes. Use `UDIV`, `UMOD` and
the `UL*`/`UG*` comparisons for unsigned word semantics. `U2F`
rounds a full unsigned word to the nearest F64 value; `F2U` truncates
toward zero, saturates to the unsigned range, and returns zero for NaN.
The integer memory binding still chooses read signedness and write width
from the same AIR memory immediate.
