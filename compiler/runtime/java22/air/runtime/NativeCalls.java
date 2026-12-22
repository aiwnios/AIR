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
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReferenceArray;

/**
 * Optional Java 22+ bridge for trusted, explicitly registered call targets.
 * The application supplies either a live native symbol or a Java method handle.
 * Invoke never resolves a name or converts an unregistered token into an address.
 */
public final class NativeCalls {
    // Separate managed tokens from the native addresses accepted by register.
    private static final long MANAGED_TAG = 0x4641495200000000L;
    private static final long MANAGED_ID_MASK = 0xffffffffL;
    private static final AtomicLong NEXT_MANAGED_ID = new AtomicLong(1);
    private static final ConcurrentMap<Long, Registration> NATIVE = new ConcurrentHashMap<>();
    // Managed IDs are dense and never reused. Each registration lives in
    // exactly one place until close: an indexed slot, or the overflow map
    // when an older generation still occupies that slot. Avoid boxing a
    // Long on every generated callback, without retaining retired targets.
    private static final AtomicReferenceArray<Registration> MANAGED = new AtomicReferenceArray<>(8192);
    private static final ConcurrentMap<Long, Registration> OVERFLOW = new ConcurrentHashMap<>();
    private static final MethodHandle UNPACK_F = adapter("unpackF", float.class, long.class);
    private static final MethodHandle UNPACK_D = adapter("unpackD", double.class, long.class);
    private static final MethodHandle PACK_F = adapter("packF", long.class, float.class);
    private static final MethodHandle PACK_D = adapter("packD", long.class, double.class);

    private NativeCalls() {
    }

    public static final class Registration implements AutoCloseable {
        private final long handle;
        private final String signature;
        private final MethodHandle call;
        private final MethodHandle direct;

        private Registration(long handle, String signature, MethodHandle call, MethodHandle direct) {
            this.handle = handle;
            this.signature = signature;
            this.call = call;
            this.direct = direct;
        }

        /** AIR call target: a native address or an opaque, call-only managed token. */
        public long handle() {
            return handle;
        }

        /** Prevent future lookups. The caller must let outstanding calls return before unloading. */
        @Override
        public void close() {
            if (!hasManagedTag(handle))
                NATIVE.remove(handle, this);
            else if (!MANAGED.compareAndSet(slot(handle), this, null))
                OVERFLOW.remove(handle, this);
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
        if (!symbol.isNative() || !symbol.scope().isAlive() || symbol.address() == 0) {
            throw new IllegalArgumentException("Expected a live, non-null native symbol");
        }
        long address = symbol.address();
        if (hasManagedTag(address)) {
            throw new IllegalArgumentException("Native symbol collides with reserved managed handles");
        }

        MethodType type = parse(signature);
        MemoryLayout[] parameters = new MemoryLayout[type.parameterCount()];
        for (int i = 0; i < parameters.length; ++i) {
            parameters[i] = layout(type.parameterType(i));
        }
        FunctionDescriptor desc = FunctionDescriptor.of(layout(type.returnType()), parameters);
        MethodHandle call = Linker.nativeLinker().downcallHandle(symbol, desc);
        MethodHandle direct = rawDirect(call, type);
        Registration entry = new Registration(
                address, signature, direct.asSpreader(long[].class, type.parameterCount()), direct);
        if (NATIVE.putIfAbsent(entry.handle, entry) != null) {
            throw new IllegalArgumentException("Native symbol already registered");
        }
        return entry;
    }

    /**
     * Register a trusted Java method handle with the same exact J/F/D signature.
     * The returned token identifies the method for AIR calls only. It is not a
     * memory address and is never passed to the foreign linker.
     */
    public static Registration registerManaged(MethodHandle target, String signature) {
        return new ManagedTarget(target, signature).register();
    }

    /**
     * A Java target adapted by its owner before publication. Its lifetime is
     * independent of its public tokens: unregistering a token prevents new
     * lookups, but an owner that already acquired the target can finish a call.
     * There is intentionally no way to obtain this object from a token.
     */
    public static final class ManagedTarget {
        private final String signature;
        private final MethodHandle call;
        private final MethodHandle direct;

        public ManagedTarget(MethodHandle target, String signature) {
            Objects.requireNonNull(target, "target");
            MethodType type = parse(signature);
            if (!type.equals(target.type())) {
                throw new IllegalArgumentException("Managed method type does not match signature");
            }
            this.signature = signature;
            this.direct = rawDirect(target, type);
            this.call = direct.asSpreader(long[].class, type.parameterCount());
        }

        public long invoke(long[] rawArgs) {
            return invokeAdapted(call, rawArgs, signature);
        }

        public Registration register() {
            long id = NEXT_MANAGED_ID.getAndUpdate(value -> value <= MANAGED_ID_MASK ? value + 1 : value);
            if (id > MANAGED_ID_MASK)
                throw new IllegalStateException("Out of managed call handles");

            Registration entry = new Registration(MANAGED_TAG | id, signature, call, direct);
            if (!MANAGED.compareAndSet(slot(entry.handle), null, entry))
                OVERFLOW.put(entry.handle, entry);
            return entry;
        }
    }

    /**
     * Call a registered native or managed target with raw carriers. The low 32
     * bits of an F argument are IEEE-754 float bits. D uses all 64 bits. An F
     * result is zero-extended into the returned long.
     */
    public static long invoke(long handle, long[] rawArgs, String signature) {
        return invokeRegistered(
                hasManagedTag(handle) ? managed(handle) : NATIVE.get(handle), rawArgs, signature);
    }

    /**
     * Call a registered Java method only. A raw address, even one registered
     * for the matching native-call signature, cannot enter this dispatch.
     */
    public static long invokeManaged(long handle, long[] rawArgs, String signature) {
        if (!hasManagedTag(handle)) {
            throw new IllegalArgumentException("Expected a managed AIR call handle");
        }
        return invokeRegistered(managed(handle), rawArgs, signature);
    }

    /** Zero-allocation 4-arg managed call (e.g. DCTransform). */
    public static long invokeManaged4(
            long handle, long a0, long a1, long a2, long a3, String signature) {
        Registration entry = managed(handle);
        if (entry == null)
            throw new IllegalArgumentException("Call handle and signature are not registered");
        try {
            return (long) entry.direct.invokeExact(a0, a1, a2, a3);
        } catch (RuntimeException | Error e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException("Registered call failed", t);
        }
    }

    /** Zero-allocation 5-arg managed call (e.g. DCLighting). */
    public static long invokeManaged5(
            long handle, long a0, long a1, long a2, long a3, long a4, String signature) {
        Registration entry = managed(handle);
        if (entry == null)
            throw new IllegalArgumentException("Call handle and signature are not registered");
        try {
            return (long) entry.direct.invokeExact(a0, a1, a2, a3, a4);
        } catch (RuntimeException | Error e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException("Registered call failed", t);
        }
    }

    private static boolean hasManagedTag(long handle) {
        return (handle & ~MANAGED_ID_MASK) == MANAGED_TAG;
    }

    private static int slot(long handle) {
        return (int) handle & (MANAGED.length() - 1);
    }

    private static Registration managed(long handle) {
        Registration entry = MANAGED.get(slot(handle));
        return entry != null && entry.handle == handle ? entry : OVERFLOW.get(handle);
    }

    private static long invokeRegistered(Registration entry, long[] rawArgs, String signature) {
        if (entry == null || !entry.signature.equals(signature)) {
            throw new IllegalArgumentException("Call handle and signature are not registered");
        }
        return invokeAdapted(entry.call, rawArgs, signature);
    }

    private static long invokeAdapted(MethodHandle call, long[] rawArgs, String signature) {
        if (rawArgs == null || rawArgs.length != signature.length() - 2) {
            throw new IllegalArgumentException("Argument count does not match registered signature");
        }
        try {
            return (long) call.invokeExact(rawArgs);
        } catch (RuntimeException | Error e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException("Registered call failed", t);
        }
    }

    private static MethodType parse(String signature) {
        Objects.requireNonNull(signature, "signature");
        int args = signature.length() - 2;
        if (args < 0 || args > 64 || signature.charAt(args) != ':') {
            throw new IllegalArgumentException("Expected J/F/D arguments followed by : and a J/F/D result");
        }
        Class<?>[] parameters = new Class<?>[args];
        for (int i = 0; i < args; ++i)
            parameters[i] = carrier(signature.charAt(i));
        return MethodType.methodType(carrier(signature.charAt(args + 1)), parameters);
    }

    private static Class<?> carrier(char type) {
        return switch (type) {
            case 'J' -> long.class;
            case 'F' -> float.class;
            case 'D' -> double.class;
            default -> throw new IllegalArgumentException("Unsupported call carrier: " + type);
        };
    }

    private static MethodHandle rawDirect(MethodHandle call, MethodType type) {
        MethodHandle[] adapters = new MethodHandle[type.parameterCount()];
        for (int i = 0; i < adapters.length; ++i) {
            Class<?> param = type.parameterType(i);
            adapters[i] = param == float.class ? UNPACK_F : param == double.class ? UNPACK_D : null;
        }
        call = MethodHandles.filterArguments(call, 0, adapters);
        Class<?> result = type.returnType();
        if (result != long.class) {
            call = MethodHandles.filterReturnValue(call, result == float.class ? PACK_F : PACK_D);
        }
        return call;
    }

    private static MemoryLayout layout(Class<?> type) {
        if (type == long.class)
            return ValueLayout.JAVA_LONG;
        if (type == float.class)
            return ValueLayout.JAVA_FLOAT;
        if (type == double.class)
            return ValueLayout.JAVA_DOUBLE;
        throw new AssertionError(type);
    }

    private static MethodHandle adapter(String name, Class<?> dest, Class<?> src) {
        try {
            return MethodHandles.lookup().findStatic(
                    NativeCalls.class, name, MethodType.methodType(dest, src));
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    private static float unpackF(long bits) {
        return Float.intBitsToFloat((int) bits);
    }

    private static double unpackD(long bits) {
        return Double.longBitsToDouble(bits);
    }

    private static long packF(float value) {
        return Integer.toUnsignedLong(Float.floatToRawIntBits(value));
    }

    private static long packD(double value) {
        return Double.doubleToRawLongBits(value);
    }
}
