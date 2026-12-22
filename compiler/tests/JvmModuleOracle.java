import java.util.Random;

/** Invoke generated methods as an ordinary Java caller, with no AIR runtime. */
public final class JvmModuleOracle {
    private static int checked;

    private static void equal(String what, long actual, long expected) {
        if (actual != expected)
            throw new AssertionError(what + ": expected " + expected + ", got " + actual);
        ++checked;
    }

    public static void main(String[] args) {
        long count = 0xfedcba9876543210L;
        equal("counter initializer", AirModule.readValue(), count);
        equal("other initializer", AirModule.other(), 0x100000005L);
        Random random = new Random(0x4149524dL);
        for (int i = 0; i < 2048; ++i) {
            long delta = random.nextLong();
            count += delta;
            equal("forward call then shared read", AirModule.pipeline(delta), count * 2);
            equal("shared field after call", AirModule.readValue(), count);
            count -= i;
            equal("direct Java call into same field", AirModule.bump(-i), count);
            equal("independent field", AirModule.other(), 0x100000005L);
            float f = Float.intBitsToFloat(random.nextInt());
            equal("F32 method and call descriptor", Float.floatToIntBits(AirModule.forwardFloat(f)),
                    Float.floatToIntBits(f));
        }
        for (long v : new long[] {0, -1, Long.MIN_VALUE, Long.MAX_VALUE}) {
            AirModule.set(v);
            equal("void global store", AirModule.readValue(), v);
            AirModule.setViaCall(~v);
            equal("void calling void", AirModule.readValue(), ~v);
        }
        equal("raw signed zero through a typed call", Float.floatToRawIntBits(AirModule.forwardFloat(-0.0f)),
                0x80000000);
        long value = 1;
        equal("negative recursion input", AirModule.factorial(-7), 1);
        for (int n = 0; n < 24; ++n) {
            if (n > 1)
                value *= n;
            equal("recursive call", AirModule.factorial(n), value);
        }
        System.out.println(checked + " module oracle checks passed");
    }
}
