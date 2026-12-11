import air.runtime.NativeCalls;
import java.lang.foreign.Arena;
import java.lang.foreign.Linker;
import java.lang.foreign.SymbolLookup;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.nio.file.Path;

public final class JvmManagedModuleOracle {
    public static double left(long j, float f, double d) { return d - j * f; }
    public static double right(long j, float f, double d) { return d + j * f; }
    public static long plus(long j) { return j + 8; }

    private static void rejected(Runnable action) {
        try {
            action.run();
            throw new AssertionError("incorrectly accepted an unmanaged or mismatched call");
        } catch (IllegalArgumentException expected) {}
    }

    private static void nativeRejection(Path path) {
        try (var arena = Arena.ofConfined()) {
            var symbol = SymbolLookup.libraryLookup(path, arena).find("air_managed_probe").orElseThrow();
            try (var registered = NativeCalls.register(symbol, "J:J")) {
                long address = registered.handle();
                if (NativeCalls.invoke(address, new long[] {3}, "J:J") != 41)
                    throw new AssertionError("native control did not execute");
                rejected(() -> ManagedModule.step(address,3));
                rejected(() -> ManagedUnsafe.step(address,3));
                rejected(() -> NativeCalls.invokeManaged(address,new long[] {3},"J:J"));
            }
        }
        System.out.println("Managed call sites reject even a registered, same-signature native address");
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 0) { nativeRejection(Path.of(args[0])); return; }
        // Prove the JVM rejects restricted FFM access in this test process.
        try {
            Linker.nativeLinker().downcallHandle(java.lang.foreign.FunctionDescriptor.ofVoid());
            throw new AssertionError("FFM is not denied");
        } catch (IllegalCallerException expected) {}
        var lookup = MethodHandles.lookup();
        var mixed = MethodType.methodType(double.class,long.class,float.class,double.class);
        long expired;
        try (var a = NativeCalls.registerManaged(lookup.findStatic(JvmManagedModuleOracle.class,"left",mixed),"JFD:D");
             var b = NativeCalls.registerManaged(lookup.findStatic(JvmManagedModuleOracle.class,"right",mixed),"JFD:D");
             var step = NativeCalls.registerManaged(lookup.findStatic(JvmManagedModuleOracle.class,"plus",
                MethodType.methodType(long.class,long.class)),"J:J")) {
            for (long i = 0; i < 2048; i++) {
                float f = (i % 5) * 0.125f;
                double d = i * 0.03125;
                long choose = i & 1;
                double expect = choose != 0 ? left(i,f,d) : right(i,f,d);
                if (ManagedModule.pick(a.handle(),b.handle(),choose,i,f,d) != expect ||
                    ManagedUnsafe.pick(a.handle(),b.handle(),choose,i,f,d) != expect ||
                    ManagedModule.step(step.handle(),i) != i + 8 || ManagedModule.add(i) != i + 8)
                    throw new AssertionError("incorrect managed dispatch");
            }
            rejected(() -> ManagedModule.step(0x1234,11));
            rejected(() -> ManagedUnsafe.step(0,11));
            rejected(() -> ManagedModule.step(0x46414952ffffffffL,11));
            rejected(() -> ManagedModule.step(a.handle(),11));
            rejected(() -> NativeCalls.invokeManaged(step.handle(),new long[0],"J:J"));
            expired = step.handle();
        }
        rejected(() -> ManagedModule.step(expired,11));
        System.out.println("2,048 iterations of two managed targets and J/F/D signature checks with FFM denied");
    }
}
