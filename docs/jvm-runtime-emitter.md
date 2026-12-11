# JVM-resident i64 AIR emission

`air.runtime.AirWordClass` emits and loads no compiler library. It accepts
block-local AIR values, mutable virtual variables, and control-flow exits,
and builds a Java class with the JDK 24 Class-File API. The caller chooses when
and where to define the returned bytes. It does not import an Aiwnios parser,
parse source, or constant-fold the source on the caller's behalf.

This is a small in-JVM backend profile. It supports signed i64 arithmetic
and comparisons, bit operations, virtual variables, scalar arguments, and
return or branch exits. It is not a replacement for AIR's full C JVM writer:
floats, external calls and module relocations are not part of this interface.

```sh
javac --release 24 -d /tmp/air-word-classes \
  runtime/java24/air/runtime/AirWordClass.java tests/JvmWordClassOracle.java
java -Xverify:all --illegal-native-access=deny -cp /tmp/air-word-classes JvmWordClassOracle
```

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
