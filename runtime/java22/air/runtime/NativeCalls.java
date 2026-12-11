package air.runtime;

import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.util.Objects;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentMap;

/**
 * Optional Java 22+ bridge for trusted, explicitly registered native symbols.
 * No names or addresses are resolved by invoke; the application owns linkage
 * and must keep the defining native library and its symbol alive during calls.
 */
public final class NativeCalls {
    private static final ConcurrentMap<Long, Registration> REGISTERED = new ConcurrentHashMap<>();
    private static final MethodHandle UNPACK_F = adapter("unpackF", float.class, long.class);
    private static final MethodHandle UNPACK_D = adapter("unpackD", double.class, long.class);
    private static final MethodHandle PACK_F = adapter("packF", long.class, float.class);
    private static final MethodHandle PACK_D = adapter("packD", long.class, double.class);

    private NativeCalls() {}

    public static final class Registration implements AutoCloseable {
        private final long address;
        private final String signature;
        private final MethodHandle call;

        private Registration(long address, String signature, MethodHandle call) {
            this.address = address;
            this.signature = signature;
            this.call = call;
        }

        /** Prevent new lookups. The caller must let outstanding calls return before unloading. */
        @Override public void close() {
            REGISTERED.remove(address, this);
        }
    }

    /**
     * Register a live, trusted native function symbol for one exact ABI signature.
     * Each argument and the result are J (64-bit integer), F (float), or D (double),
     * separated by a single colon, e.g. JFD:J, :D. No pointers or varargs.
     * The caller is responsible for matching the actual native prototype.
     */
    public static Registration register(MemorySegment symbol, String signature) {
        Objects.requireNonNull(symbol, "symbol");
        Objects.requireNonNull(signature, "signature");
        if (!symbol.isNative() || symbol.address() == 0 || !symbol.scope().isAlive()) {
            throw new IllegalArgumentException("Expected a live, non-null native symbol");
        }
        int args = signature.length() - 2;
        if (args < 0 || args > 64 || signature.charAt(args) != ':') {
            throw new IllegalArgumentException("Expected J/F/D arguments followed by : and a J/F/D result");
        }

        MemoryLayout[] parameters = new MemoryLayout[args];
        MethodHandle[] adapters = new MethodHandle[args];
        for (int i = 0; i < args; ++i) {
            char type = signature.charAt(i);
            parameters[i] = layout(type);
            adapters[i] = type == 'F' ? UNPACK_F : type == 'D' ? UNPACK_D : null;
        }
        char result = signature.charAt(args + 1);
        FunctionDescriptor type = FunctionDescriptor.of(layout(result), parameters);
        MethodHandle call = Linker.nativeLinker().downcallHandle(symbol, type);
        call = MethodHandles.filterArguments(call, 0, adapters);
        if (result != 'J') {
            call = MethodHandles.filterReturnValue(call, result == 'F' ? PACK_F : PACK_D);
        }
        call = call.asSpreader(long[].class, args);
        Registration entry = new Registration(symbol.address(), signature, call);
        if (REGISTERED.putIfAbsent(entry.address, entry) != null) {
            throw new IllegalArgumentException("Native symbol already registered");
        }
        return entry;
    }

    /**
     * Call a registered native symbol with raw carriers. The low 32 bits of an F
     * argument are IEEE-754 float bits. D uses all 64 bits. An F result is
     * zero-extended into the returned long.
     */
    public static long invoke(long address, long[] rawArgs, String signature) {
        Registration entry = REGISTERED.get(address);
        if (entry == null || !entry.signature.equals(signature)) {
            throw new IllegalArgumentException("Native address and signature are not registered");
        }
        if (rawArgs == null || rawArgs.length != signature.length() - 2) {
            throw new IllegalArgumentException("Native argument count does not match signature");
        }
        try {
            return (long) entry.call.invokeExact(rawArgs);
        } catch (RuntimeException | Error e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException("Native call failed", t);
        }
    }

    private static MemoryLayout layout(char type) {
        switch (type) {
            case 'J': return ValueLayout.JAVA_LONG;
            case 'F': return ValueLayout.JAVA_FLOAT;
            case 'D': return ValueLayout.JAVA_DOUBLE;
            default: throw new IllegalArgumentException("Unsupported native carrier: " + type);
        }
    }

    private static MethodHandle adapter(String name, Class<?> dest, Class<?> src) {
        try {
            return MethodHandles.lookup().findStatic(
                NativeCalls.class, name, MethodType.methodType(dest, src));
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    private static float unpackF(long bits) { return Float.intBitsToFloat((int) bits); }
    private static double unpackD(long bits) { return Double.longBitsToDouble(bits); }
    private static long packF(float value) { return Integer.toUnsignedLong(Float.floatToRawIntBits(value)); }
    private static long packD(double value) { return Double.doubleToRawLongBits(value); }
}
