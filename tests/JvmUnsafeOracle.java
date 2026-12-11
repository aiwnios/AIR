import air.runtime.NativeMemory;
import java.nio.ByteOrder;
import java.util.Random;

class JvmUnsafeOracle {
    private static final boolean LE = ByteOrder.nativeOrder() == ByteOrder.LITTLE_ENDIAN;
    private static int checks;

    private static void expect(long got, long want) {
        ++checks;
        if (got != want) {
            throw new AssertionError(Long.toHexString(got) + " vs " + Long.toHexString(want));
        }
    }

    private static void putBytes(long addr, long bits, int width) {
        for (int i = 0; i < width; ++i) {
            NativeMemory.store(addr + i, bits >>> (8 * (LE ? i : width - 1 - i)), 1);
        }
    }

    private static void guards(long addr, int width) {
        NativeMemory.store(addr - 1, 0x51, 1);
        NativeMemory.store(addr + width, 0x52, 1);
    }

    private static void checkBytes(long addr, int width, long want) {
        expect(NativeMemory.load(addr - 1, 1), 0x51);
        expect(NativeMemory.load(addr + width, 1), 0x52);
        for (int i = 0; i < width; ++i) {
            expect(NativeMemory.load(addr + i, 1), (want >>> (8 * (LE ? i : width - 1 - i))) & 255);
        }
    }

    public static void main(String[] args) {
        long mem = NativeMemory.allocate(128);
        try {
            Random rng = new Random(619224L);
            for (int i = 0; i < 2048; ++i) {
                int offset = i % 8;
                long src = mem + 8 + offset;
                long dst = mem + 40 + offset;
                long a = rng.nextLong();
                long b = rng.nextLong();

                putBytes(src, a, 1);
                guards(dst, 1);
                expect(Signed8.apply(src, dst, b), (byte) a);
                expect(Unsigned8.apply(src), a & 255);
                checkBytes(dst, 1, b);

                putBytes(src, a, 2);
                guards(dst, 2);
                expect(Signed16.apply(src, dst, b), (short) a);
                expect(Unsigned16.apply(src), a & 65535);
                checkBytes(dst, 2, b);

                putBytes(src, a, 4);
                guards(dst, 4);
                expect(Signed32.apply(src, dst, b), (int) a);
                expect(Unsigned32.apply(src), a & 0xffffffffL);
                checkBytes(dst, 4, b);

                putBytes(src, a, 8);
                guards(dst, 8);
                expect(Signed64.apply(src, dst, b), a);
                expect(Unsigned64.apply(src), a);
                checkBytes(dst, 8, b);

                // Java may quiet signaling NaNs on copies. Test quiet NaN bit
                // patterns and negative zero deliberately.
                int fa = (int) a;
                int fb = (int) b;
                if (Float.isNaN(Float.intBitsToFloat(fa))) fa |= 0x00400000;
                if (Float.isNaN(Float.intBitsToFloat(fb))) fb |= 0x00400000;
                if (i < 8) { fa = 0x80000000; fb = 0x7fc7442f; }
                putBytes(src, fa, 4);
                guards(dst, 4);
                expect(Float.floatToRawIntBits(Float32.apply(src, dst, Float.intBitsToFloat(fb))), fa);
                checkBytes(dst, 4, fb);

                if (Double.isNaN(Double.longBitsToDouble(a))) a |= 0x0008000000000000L;
                if (Double.isNaN(Double.longBitsToDouble(b))) b |= 0x0008000000000000L;
                if (i < 8) { a = 0x7ffc0123456789abL; b = 0x8000000000000000L; }
                putBytes(src, a, 8);
                guards(dst, 8);
                expect(Double.doubleToRawLongBits(Float64.apply(src, dst, Double.longBitsToDouble(b))), a);
                checkBytes(dst, 8, b);
            }
        } finally {
            NativeMemory.free(mem);
        }
        System.out.println(checks + " native-memory checks passed over 8 alignments");
    }
}
