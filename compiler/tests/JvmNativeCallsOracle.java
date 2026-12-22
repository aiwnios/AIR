import air.runtime.NativeCalls;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.nio.file.Path;

class JvmNativeCallsOracle {
    private static void expect(long got, long want) {
        if (got != want)
            throw new AssertionError(Long.toHexString(got) + " vs " + Long.toHexString(want));
    }

    private static void reject(Runnable call) {
        try {
            call.run();
        } catch (IllegalArgumentException ex) {
            return;
        }
        throw new AssertionError("Expected an invalid registration or call to be rejected");
    }

    private static long bits(float x) {
        return Integer.toUnsignedLong(Float.floatToRawIntBits(x));
    }

    private static long bits(double x) {
        return Double.doubleToRawLongBits(x);
    }

    public static void main(String[] args) {
        try (var arena = Arena.ofConfined()) {
            var lib = SymbolLookup.libraryLookup(Path.of(args[0]), arena);
            var mix = lib.find("air_test_mix").orElseThrow();
            var integer = lib.find("air_test_integer").orElseThrow();
            var floating = lib.find("air_test_float").orElseThrow();
            var noargs = lib.find("air_test_noargs").orElseThrow();

            reject(() -> NativeCalls.invoke(0, new long[0], ":D"));
            reject(() -> NativeCalls.invoke(mix.address(), new long[3], "JFJ:D"));
            reject(() -> NativeCalls.register(MemorySegment.ofArray(new byte[8]), ":J"));
            reject(() -> NativeCalls.register(MemorySegment.NULL, ":J"));
            reject(() -> NativeCalls.register(mix, "JPJ:D"));
            reject(() -> NativeCalls.register(mix, "JFJ:V"));
            reject(() -> NativeCalls.register(mix, "JFJD"));
            reject(() -> NativeCalls.register(mix, "J".repeat(65) + ":D"));
            try (var regMix = NativeCalls.register(mix, "JFJ:D");
                    var regInteger = NativeCalls.register(integer, "JFD:J");
                    var regFloat = NativeCalls.register(floating, "FD:F");
                    var regNoargs = NativeCalls.register(noargs, ":D")) {
                reject(() -> NativeCalls.register(mix, "JFJ:F"));
                reject(() -> NativeCalls.invoke(mix.address(), new long[3], "JFJ:F"));
                reject(() -> NativeCalls.invoke(mix.address(), new long[2], "JFJ:D"));
                for (int i = 0; i < 2048; ++i) {
                    long a = 0x123456789abL + i;
                    long c = -0x56789abcd01L + i;
                    float b = (i - 1024) / 8.0f;
                    double d = (i - 1024) / 4.0;
                    expect(NativeCalls.invoke(mix.address(), new long[] {a, bits(b), c}, "JFJ:D"),
                            bits(a % 1024 + (double) b * 2 - c % 256));
                    expect(NativeCalls.invoke(integer.address(), new long[] {a, bits(b), bits(d)}, "JFD:J"),
                            (a ^ (long) (b * 16)) + (long) (d * 32));
                    expect(NativeCalls.invoke(floating.address(), new long[] {bits(b), bits(d)}, "FD:F"),
                            bits(b + (float) d));
                }
                expect(NativeCalls.invoke(noargs.address(), new long[0], ":D"), bits(-0.0));
            }
            reject(() -> NativeCalls.invoke(mix.address(), new long[3], "JFJ:D"));
            try (var reg = NativeCalls.register(mix, "JFJ:D")) {
                expect(NativeCalls.invoke(mix.address(), new long[] {1, bits(2.5f), 3}, "JFJ:D"), bits(3.0));
            }
        }
        System.out.println(
                "6146 FFM result checks passed; unregistered, mismatched and closed registrations rejected");
    }
}
