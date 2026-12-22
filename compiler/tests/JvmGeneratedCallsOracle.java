import air.runtime.NativeCalls;
import java.lang.foreign.Arena;
import java.lang.foreign.SymbolLookup;
import java.nio.file.Path;

class JvmGeneratedCallsOracle {
    private static void reject(Runnable call) {
        try {
            call.run();
        } catch (IllegalArgumentException ex) {
            return;
        }
        throw new AssertionError("Expected unregistered native call to be rejected");
    }

    public static void main(String[] args) {
        try (var arena = Arena.ofConfined()) {
            var lib = SymbolLookup.libraryLookup(Path.of(args[0]), arena);
            var mix = lib.find("air_test_mix").orElseThrow();
            reject(() -> NativeMix.apply(mix.address(), 7L, 2.5f, 3L));
            try (var reg = NativeCalls.register(mix, "JFJ:D")) {
                for (int i = 0; i < 2048; ++i) {
                    long a = 0x123456789abL + i;
                    long c = -0x56789abcd01L + i;
                    float b = (i - 1024) / 8.0f;
                    double want = a % 1024 + (double) b * 2 - c % 256;
                    double got = NativeMix.apply(mix.address(), a, b, c);
                    if (Double.doubleToRawLongBits(got) != Double.doubleToRawLongBits(want))
                        throw new AssertionError(got + " vs " + want);
                }
            }
            reject(() -> NativeMix.apply(mix.address(), 7L, 2.5f, 3L));
        }
        System.out.println(
                "2048 generated AIR → JVM → FFM calls passed; calls without registration rejected");
    }
}
