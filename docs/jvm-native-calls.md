# Registered native calls from JVM code

The optional [NativeCalls runtime](../runtime/java22/air/runtime/NativeCalls.java)
uses [Java's Foreign Function & Memory API](https://openjdk.org/jeps/454).
Compile it with JDK 22 or later. It is separate from the load/store runtime
and is not needed by memory-free Java classes. It only calls functions that
the Java host explicitly registers from a loaded native library in the same
process. An address or a signature supplied by generated code does not
register a function or resolve a symbol.

Use the actual native prototype when registering. For each argument and
the result, use `J` for `int64_t`/`uint64_t`, `F` for `float`, or `D` for
`double`. Separate the result with a colon. For example, `JFJ:D` is
`double f(int64_t, float, int64_t)`; `:D` takes no arguments. Fixed signatures
up to 64 arguments are accepted. This interface does not implement native
pointer parameters, variadics, structs, void returns, or callbacks.
JVM code passes the carrier bits in a `long[]`; float uses its low 32 bits.

```java
try (Arena arena = Arena.ofConfined()) {
    SymbolLookup library = SymbolLookup.libraryLookup(path, arena);
    MemorySegment symbol = library.find("mix").orElseThrow();
    try (var registration = NativeCalls.register(symbol, "JFJ:D")) {
        long[] raw = {7L, Integer.toUnsignedLong(Float.floatToRawIntBits(2.5f)), 3L};
        double result = Double.longBitsToDouble(
            NativeCalls.invoke(symbol.address(), raw, "JFJ:D"));
        // A generated caller can forward the symbol address instead.
    }
}
```

The host owns the library lifetime. Stop callers and let any in-flight
calls return before unloading it. Register only symbols and prototypes
you trust: an incorrect ABI description can corrupt memory or crash the
JVM. This bridge is not a sandbox and it is not an Aiwnios runtime. When
the application is on the classpath, enable FFM native access with
`--enable-native-access=ALL-UNNAMED`; for a named module, enable access for
that module instead. The bridge does not change or bypass native access
policy.

On Linux, build a small test library and run the runtime oracle with:

```sh
tests/test_jvm_native_calls.sh
```


Pass a built `airc` binary to the script to also emit the
[named AIR example](../examples/native_mix.air) and run it against the
same library. The example uses `airc emit jvm-unsafe`; plain `jvm` still
rejects native calls.

```sh
tests/test_jvm_native_calls.sh ./build/airc
```
