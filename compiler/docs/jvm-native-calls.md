# Registered calls from JVM code

The optional [NativeCalls runtime](../runtime/java22/air/runtime/NativeCalls.java)
can invoke native symbols through [Java's Foreign Function & Memory API](https://openjdk.org/jeps/454)
or use Java methods as managed builtins.

## Native symbols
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


## Managed Java builtins

If a host operation already has a Java implementation, register its trusted
`MethodHandle` with `NativeCalls.registerManaged`. The handle's primitive Java
type must exactly match the same `J/F/D` signature. No reflection or
symbol lookup happens inside the bridge.

```java
// Host code supplies the handle for a known double(long, float, long) method.
try (var builtin = NativeCalls.registerManaged(hostMethod, "JFJ:D")) {
    double result = NativeMix.apply(builtin.handle(), 7L, 2.5f, 3L);
}
```

Pass `builtin.handle()` only as the AIR call operand. It is an opaque token,
not a native address; do not dereference it or serialize it. Closing the
registration prevents future lookups, and does not cancel calls already
in progress. The managed path does not use FFM or require native access
permission, but this shared runtime still requires Java 22 or later.

```sh
tests/test_jvm_managed_calls.sh ./build/airc
```

## Managed-only indirect sites in JVM modules

With the module embedding API, set `AirJvmMethod.managed_calls` to an array
of AIR value IDs and `nmanaged_calls` to its length. Each ID must identify a
fixed indirect `AIR_CALL` and must not also appear in `calls`. The operand
must supply a 64-bit managed token, for example from a parameter or a load
of a token supplied by the host. A site uses the same fixed `J/F/D` carrier
signature as `registerManaged`. There is no implicit void-to-value
conversion, variadic call, or default handling for unbound sites.

A marked site always calls `NativeCalls.invokeManaged`. It checks the
managed tag and the exact registration and signature in the managed-only
table. Even a matching registered native address is rejected. This
works with native access denied and does not require the module's
native-memory option. Unmarked module calls still require explicit local
or imported static bindings. The single-function unsafe profile's existing
call behavior is unchanged.
