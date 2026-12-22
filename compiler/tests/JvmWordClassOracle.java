import air.runtime.AirWordClass;
import java.lang.reflect.InvocationTargetException;
import java.util.List;

import static air.runtime.AirWordClass.Exit.*;
import static air.runtime.AirWordClass.Op.*;

public final class JvmWordClassOracle {
    private static AirWordClass.Value v(AirWordClass.Op op, int a, int b, long imm) {
        return new AirWordClass.Value(op, a, b, imm);
    }

    private static AirWordClass.Block b(
            AirWordClass.Exit exit, int val, int target, int other, AirWordClass.Value... values) {
        return new AirWordClass.Block(List.of(values), exit, val, target, other);
    }

    private static Class<?> load(byte[] bytes) {
        return new ClassLoader() {
            Class<?> loadBytes() {
                return defineClass(null, bytes, 0, bytes.length);
            }
        }.loadBytes();
    }

    private static long cell;

    public static long load(long addr, int mode) {
        if (addr != 17 || mode != 8)
            throw new AssertionError("wrong load");
        return cell;
    }

    public static void store(long addr, long bits, int mode) {
        if (addr != 17 || mode != 8)
            throw new AssertionError("wrong store");
        cell = bits;
    }

    private static double fcell;

    public static double loadF64(long addr) {
        if (addr != 17)
            throw new AssertionError("wrong F64 load");
        return fcell;
    }

    public static void storeF64(long addr, double data) {
        if (addr != 17)
            throw new AssertionError("wrong F64 store");
        fcell = data;
    }

    public static void main(String[] args) throws Exception {
        byte[] foo = AirWordClass.emit("ManagedAirLoop", "sum", 1, 2,
                List.of(b(JUMP, 0, 1, 0, v(ARG, 0, 0, 0), v(VSET, 0, 0, 0)),
                        b(JZ, 2, 3, 2, v(VGET, 0, 0, 0), v(IMM, 0, 0, 0), v(SGT, 0, 1, 0)),
                        b(JUMP, 0, 1, 0, v(VGET, 0, 0, 1), v(VGET, 0, 0, 0), v(ADD, 0, 1, 0),
                                v(VSET, 2, 0, 1), v(IMM, 0, 0, 1), v(SUB, 1, 4, 0), v(VSET, 5, 0, 0)),
                        b(RET, 0, 0, 0, v(VGET, 0, 0, 1))));
        var sum = load(foo).getMethod("sum", long.class);
        for (long i = -500; i <= 500; i++) {
            long expected = i < 0 ? 0 : i * (i + 1) / 2;
            if ((long) sum.invoke(null, i) != expected)
                throw new AssertionError("Wrong result for " + i);
        }
        byte[] divBytes = AirWordClass.emit("ManagedAirDiv", "div", 2, 0,
                List.of(b(RET, 2, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(SDIV, 0, 1, 0))));
        var div = load(divBytes).getMethod("div", long.class, long.class);
        if ((long) div.invoke(null, 19L, -4L) != -4)
            throw new AssertionError("Wrong signed divide");
        for (long[] args2 : new long[][] {{1L, 0L}, {Long.MIN_VALUE, -1L}}) {
            try {
                div.invoke(null, args2[0], args2[1]);
            } catch (InvocationTargetException ex) {
                if (ex.getCause() instanceof ArithmeticException)
                    continue;
                throw ex;
            }
            throw new AssertionError("Division trap lost");
        }
        try {
            AirWordClass.emit("BadManagedAir", "bad", 0, 0, List.of(b(RET, 0, 0, 0, v(COPY, 0, 0, 0))));
            throw new AssertionError("Use-before-definition accepted");
        } catch (IllegalArgumentException expected) {
        }
        var callee = new AirWordClass.Function("scaled", 2, 0,
                List.of(b(RET, 2, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(MUL, 0, 1, 0))), List.of());
        var caller = new AirWordClass.Function("through", 3, 0,
                List.of(b(RET, 4, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(ARG, 0, 0, 2), v(CALL, 0, 0, 0),
                        v(ADD, 2, 3, 0))),
                List.of(new AirWordClass.Call(1, List.of(0, 1))));
        var through = load(AirWordClass.emitModule("ManagedCall", List.of(caller, callee)))
                              .getMethod("through", long.class, long.class, long.class);
        if ((long) through.invoke(null, 6L, -5L, 7L) != -23)
            throw new AssertionError("Wrong linked call order or argument arity");
        for (var bad : List.of(new AirWordClass.Call(1, List.of(0)), new AirWordClass.Call(77, List.of(0, 1)),
                     new AirWordClass.Call(1, List.of(0, 3)))) {
            try {
                AirWordClass.emitModule("BadManagedCall",
                        List.of(new AirWordClass.Function("through", 3, 0, caller.blocks(), List.of(bad)),
                                callee));
                throw new AssertionError("Invalid AIR call accepted");
            } catch (IllegalArgumentException expected) {
            }
        }
        var memoryFn = new AirWordClass.Function("roundtrip", 2, 0,
                List.of(b(
                        RET, 3, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(STORE, 0, 1, 8), v(LOAD, 0, 0, 8))),
                List.of());
        var bound = JvmWordClassOracle.class.describeConstable().orElseThrow();
        var roundtrip = load(AirWordClass.emitModule("WordMemory", List.of(memoryFn), bound))
                                .getMethod("roundtrip", long.class, long.class);
        if ((long) roundtrip.invoke(null, 17L, -123L) != -123 || cell != -123)
            throw new AssertionError("load/store");
        try {
            AirWordClass.emitModule("NoMemory", List.of(memoryFn));
            throw new AssertionError("unbound memory");
        } catch (IllegalArgumentException expected) {
        }
        // A declared extern has an exact type but no emitted method. Its
        // MethodHandle belongs to this single hidden class, not a global map.
        var external = new AirWordClass.Function("hostRead", 2, 0, List.of(), List.of());
        var user = new AirWordClass.Function("invokeRead", 2, 0,
                List.of(b(RET, 2, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(CALL, 0, 0, 0))),
                List.of(new AirWordClass.Call(1, List.of(0, 1))));
        var importBytes = AirWordClass.emitModule(
                java.lang.constant.ClassDesc.of("BoundExtern"), List.of(user, external), null, List.of(1));
        var lookup = java.lang.invoke.MethodHandles.lookup();
        var times = lookup.findStatic(Math.class, "multiplyExact",
                java.lang.invoke.MethodType.methodType(long.class, long.class, long.class));
        var hidden = lookup.defineHiddenClassWithClassData(importBytes, List.of(times), true).lookupClass();
        if ((long) hidden.getMethod("invokeRead", long.class, long.class).invoke(null, 7L, -5L) != -35)
            throw new AssertionError("Wrong bound function dispatch");
        try {
            hidden.getDeclaredMethod("hostRead", long.class, long.class);
            throw new AssertionError("Import was exported");
        } catch (NoSuchMethodException expected) {
        }
        for (var badSlots : List.of(List.of(0), List.of(1, 1), List.of(3))) {
            try {
                AirWordClass.emitModule(java.lang.constant.ClassDesc.of("BadExtern"), List.of(user, external),
                        null, badSlots);
                throw new AssertionError("Invalid import table accepted");
            } catch (IllegalArgumentException expected) {
            }
        }
        var i64 = AirWordClass.Type.I64;
        var f64 = AirWordClass.Type.F64;
        var addTyped = new AirWordClass.Function("addTyped", 2, 1,
                List.of(b(RET, 5, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(I2F, 0, 0, 0), v(FADD, 2, 1, 0),
                        v(VSET, 3, 0, 0), v(VGET, 0, 0, 0))),
                List.of(), f64, List.of(i64, f64), List.of(f64));
        var typed = load(AirWordClass.emitModule("WordDouble", List.of(addTyped)))
                            .getMethod("addTyped", long.class, double.class);
        if (typed.getReturnType() != double.class || (double) typed.invoke(null, 2L, 3.75) != 5.75)
            throw new AssertionError("Wrong typed Java descriptor or arithmetic");
        var badFloat = new AirWordClass.Function("badFloat", 1, 0,
                List.of(b(RET, 1, 0, 0, v(ARG, 0, 0, 0), v(FNEG, 0, 0, 0))), List.of(), f64, List.of(i64),
                List.of());
        try {
            AirWordClass.emitModule("BadDouble", List.of(badFloat));
            throw new AssertionError("Ill-typed AIR floating operand accepted");
        } catch (IllegalArgumentException expected) {
        }
        var floatMemory = new AirWordClass.Function("floatMemory", 2, 0,
                List.of(b(RET, 3, 0, 0, v(ARG, 0, 0, 0), v(ARG, 0, 0, 1), v(FSTORE, 0, 1, 8),
                        v(FLOAD, 0, 0, 8))),
                List.of(), f64, List.of(i64, f64), List.of());
        var floatRoundtrip = load(AirWordClass.emitModule("WordDoubleMemory", List.of(floatMemory), bound))
                                     .getMethod("floatMemory", long.class, double.class);
        long nanBits = 0x7ff8000000000442L;
        double payload = Double.longBitsToDouble(nanBits);
        if (Double.doubleToRawLongBits((double) floatRoundtrip.invoke(null, 17L, payload)) != nanBits
                || Double.doubleToRawLongBits((double) floatRoundtrip.invoke(null, 17L, -0.0))
                        != Long.MIN_VALUE)
            throw new AssertionError("F64 memory altered a raw payload");
        try {
            AirWordClass.emitModule("UnboundFloatMemory", List.of(floatMemory));
            throw new AssertionError("Unbound F64 load/store accepted");
        } catch (IllegalArgumentException expected) {
        }
        var narrow = AirWordClass.emit("NarrowWord", "extend", 1, 0,
                List.of(b(
                        RET, 3, 0, 0, v(ARG, 0, 0, 0), v(ZEXT, 0, 0, 2), v(SEXT, 0, 0, 1), v(ADD, 1, 2, 0))));
        var extend = load(narrow).getMethod("extend", long.class);
        if ((long) extend.invoke(null, 0xdeadfffeL) != 65532)
            throw new AssertionError("Narrow signed or unsigned extension failed");
        var unsigned = new AirWordClass.Function("unsignedDouble", 1, 0,
                List.of(b(RET, 1, 0, 0, v(ARG, 0, 0, 0), v(U2F, 0, 0, 0))), List.of(), f64, List.of(i64),
                List.of());
        var fromDouble = new AirWordClass.Function("fromUnsignedDouble", 1, 0,
                List.of(b(RET, 1, 0, 0, v(ARG, 0, 0, 0), v(F2U, 0, 0, 0))), List.of(), i64, List.of(f64),
                List.of());
        var unsignedClass = load(AirWordClass.emitModule("UnsignedDouble", List.of(unsigned, fromDouble)));
        if ((double) unsignedClass.getMethod("unsignedDouble", long.class).invoke(null, -1L) != 0x1.0p64
                || (long) unsignedClass.getMethod("fromUnsignedDouble", double.class).invoke(null, Double.NaN)
                        != 0L
                || (long) unsignedClass.getMethod("fromUnsignedDouble", double.class).invoke(null, 0x1.0p64)
                        != -1L)
            throw new AssertionError("Unsigned numeric conversion failed");
        System.out.println(
                "JVM-emitted AIR loop matched 1001 inputs; divide traps, direct module calls, and invalid input checks passed");
    }
}
