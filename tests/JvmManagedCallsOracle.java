import air.runtime.NativeCalls;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;

class JvmManagedCallsOracle {
    private static long state;
    private static long calls;

    private static double update(long a, float b, long c) {
        ++calls;
        state += a - c;
        return state + (double) b;
    }

    private static void reject(Runnable call) {
        try {
            call.run();
        } catch (IllegalArgumentException ex) {
            return;
        }
        throw new AssertionError("Expected unregistered handle or mismatched signature to be rejected");
    }

    public static void main(String[] args) throws ReflectiveOperationException {
        var lookup = MethodHandles.lookup();
        var method = lookup.findStatic(JvmManagedCallsOracle.class, "update",
                MethodType.methodType(double.class, long.class, float.class, long.class));
        reject(() -> NativeCalls.registerManaged(method, "JDD:D"));
        reject(() -> NativeCalls.registerManaged(method, "JFJ:J"));
        reject(() -> NativeCalls.registerManaged(method, "JFJ:V"));
        reject(() -> NativeMix.apply(0, 7L, 2.5f, 3L));

        long handle;
        try (var reg = NativeCalls.registerManaged(method, "JFJ:D")) {
            handle = reg.handle();
            reject(() -> NativeCalls.invoke(reg.handle(), new long[3], "JFJ:J"));
            reject(() -> NativeCalls.invoke(reg.handle(), new long[2], "JFJ:D"));
            long wantState = 0;
            for (int i = 0; i < 2048; ++i) {
                long a = 0x123456789abL + i;
                long c = a - i;
                float b = (i - 1024) / 8.0f;
                wantState += a - c;
                double got = NativeMix.apply(handle, a, b, c);
                if (got != wantState + (double) b || state != wantState || calls != i + 1) {
                    throw new AssertionError("Incorrect result or managed side effect");
                }
            }
        }

        reject(() -> NativeMix.apply(handle, 7L, 2.5f, 3L));
        try (var fresh = NativeCalls.registerManaged(method, "JFJ:D")) {
            if (fresh.handle() == handle || calls != 2048) {
                throw new AssertionError("Reused opaque handle or unexpected side effect");
            }
            reject(() -> NativeMix.apply(handle, 7L, 2.5f, 3L));
        }
        System.out.println(
                "2048 generated managed calls passed, including state changes and closed-handle rejection");
    }
}
