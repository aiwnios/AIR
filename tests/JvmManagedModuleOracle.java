import air.runtime.NativeCalls;
import java.lang.foreign.Arena;
import java.lang.foreign.Linker;
import java.lang.foreign.SymbolLookup;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.nio.file.Path;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;

public final class JvmManagedModuleOracle {
    public static double left(long j, float f, double d) {
        return d - j * f;
    }

    public static double right(long j, float f, double d) {
        return d + j * f;
    }

    public static long plus(long j) {
        return j + 8;
    }

    private static long pause(CountDownLatch entered, CountDownLatch resume, long j) throws Exception {
        entered.countDown();
        if (!resume.await(10, TimeUnit.SECONDS))
            throw new AssertionError("timed out waiting for close");
        return j + 1;
    }

    // Keep an older registration live while the next ID wraps to its slot.
    private static NativeCalls.Registration nextGeneration(MethodHandle target) {
        for (int i = 1; i < 8192; ++i)
            NativeCalls.registerManaged(target, "J:J").close();
        return NativeCalls.registerManaged(target, "J:J");
    }

    private static void generations() throws Exception {
        var lookup = MethodHandles.lookup();
        var plus = lookup.findStatic(
                JvmManagedModuleOracle.class, "plus", MethodType.methodType(long.class, long.class));
        var entered = new CountDownLatch(1);
        var resume = new CountDownLatch(1);
        var paused = lookup.findStatic(JvmManagedModuleOracle.class, "pause",
                                   MethodType.methodType(long.class, CountDownLatch.class,
                                           CountDownLatch.class, long.class))
                             .bindTo(entered)
                             .bindTo(resume);
        try (var first = NativeCalls.registerManaged(paused, "J:J"); var second = nextGeneration(plus)) {
            long old = first.handle(), spill = second.handle();
            var running = new FutureTask<>(() -> ManagedModule.step(old, 3));
            Thread.startVirtualThread(running);
            try {
                if (!entered.await(10, TimeUnit.SECONDS))
                    throw new AssertionError("call did not start");
                first.close();
                rejected(() -> ManagedModule.step(old, 3));
                rejected(() -> NativeCalls.invokeManaged(spill, new long[] {3}, "D:D"));
                if (NativeCalls.invoke(spill, new long[] {3}, "J:J") != 11)
                    throw new AssertionError("lost overflow registration");
                try (var third = nextGeneration(plus)) {
                    first.close();
                    rejected(() -> ManagedModule.step(old, 3));
                    if (ManagedModule.step(spill, 4) != 12)
                        throw new AssertionError("lost live generation");
                    second.close();
                    rejected(() -> ManagedModule.step(spill, 4));
                    if (ManagedModule.step(third.handle(), 5) != 13)
                        throw new AssertionError("lost new owner");
                }
            } finally {
                resume.countDown();
            }
            if (running.get(10, TimeUnit.SECONDS) != 4)
                throw new AssertionError("retirement broke in-flight call");
        }
    }

    private static void rejected(Runnable action) {
        try {
            action.run();
            throw new AssertionError("incorrectly accepted an unmanaged or mismatched call");
        } catch (IllegalArgumentException expected) {
        }
    }

    private static void nativeRejection(Path path) {
        try (var arena = Arena.ofConfined()) {
            var symbol = SymbolLookup.libraryLookup(path, arena).find("air_managed_probe").orElseThrow();
            try (var registered = NativeCalls.register(symbol, "J:J")) {
                long address = registered.handle();
                if (NativeCalls.invoke(address, new long[] {3}, "J:J") != 41)
                    throw new AssertionError("native control did not execute");
                rejected(() -> ManagedModule.step(address, 3));
                rejected(() -> ManagedUnsafe.step(address, 3));
                rejected(() -> NativeCalls.invokeManaged(address, new long[] {3}, "J:J"));
            }
        }
        System.out.println("Managed call sites reject even a registered, same-signature native address");
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 0) {
            nativeRejection(Path.of(args[0]));
            return;
        }
        // Prove the JVM rejects restricted FFM access in this test process.
        try {
            Linker.nativeLinker().downcallHandle(java.lang.foreign.FunctionDescriptor.ofVoid());
            throw new AssertionError("FFM is not denied");
        } catch (IllegalCallerException expected) {
        }
        var lookup = MethodHandles.lookup();
        var mixed = MethodType.methodType(double.class, long.class, float.class, double.class);
        long expired;
        try (var a = NativeCalls.registerManaged(
                     lookup.findStatic(JvmManagedModuleOracle.class, "left", mixed), "JFD:D");
                var b = NativeCalls.registerManaged(
                        lookup.findStatic(JvmManagedModuleOracle.class, "right", mixed), "JFD:D");
                var step = NativeCalls.registerManaged(lookup.findStatic(JvmManagedModuleOracle.class, "plus",
                                                               MethodType.methodType(long.class, long.class)),
                        "J:J")) {
            for (long i = 0; i < 2048; i++) {
                float f = (i % 5) * 0.125f;
                double d = i * 0.03125;
                long choose = i & 1;
                double expect = choose != 0 ? left(i, f, d) : right(i, f, d);
                if (ManagedModule.pick(a.handle(), b.handle(), choose, i, f, d) != expect
                        || ManagedUnsafe.pick(a.handle(), b.handle(), choose, i, f, d) != expect
                        || ManagedModule.step(step.handle(), i) != i + 8 || ManagedModule.add(i) != i + 8)
                    throw new AssertionError("incorrect managed dispatch");
            }
            rejected(() -> ManagedModule.step(0x1234, 11));
            rejected(() -> ManagedUnsafe.step(0, 11));
            rejected(() -> ManagedModule.step(0x46414952ffffffffL, 11));
            rejected(() -> ManagedModule.step(a.handle(), 11));
            rejected(() -> NativeCalls.invokeManaged(step.handle(), new long[0], "J:J"));
            expired = step.handle();
        }
        rejected(() -> ManagedModule.step(expired, 11));
        generations();
        System.out.println(
                "2,048 iterations of two managed targets and J/F/D signature checks with FFM denied");
    }
}
