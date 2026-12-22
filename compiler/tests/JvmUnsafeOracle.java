import air.runtime.NativeMemory;
import java.nio.ByteOrder;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.util.Arrays;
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

    private static MethodHandle fn(String name, int arity) throws ReflectiveOperationException {
        Class<?>[] args = new Class<?>[arity];
        Arrays.fill(args, long.class);
        return MethodHandles.lookup().findStatic(
                Class.forName(name), "apply", MethodType.methodType(long.class, args));
    }

    private static byte[] seedMemory(long mem, int size) {
        byte[] bytes = new byte[size];
        for (int i = 0; i < size; i++) {
            bytes[i] = (byte) (i * 17 + (i >> 2) * 3);
            NativeMemory.store(mem + i, bytes[i], 1);
        }
        return bytes;
    }

    private static void bytesEqual(long mem, byte[] want) {
        for (int i = 0; i < want.length; ++i)
            expect(NativeMemory.load(mem + i, 1), want[i] & 255);
    }

    private static void bulk() throws Throwable {
        int[] sizes = {1, 2, 7, 8, 15, 16, 17, 31, 32, 63, 64, 127, 128};
        int size = 320;
        long mem = NativeMemory.allocate(size);
        try {
            for (int n : sizes) {
                MethodHandle fill = fn("Fill" + n, 1), copy = fn("Copy" + n, 2), cmp = fn("Cmp" + n, 2);
                for (int d : new int[] {0, 3, 10, 11, 12, 19, 84, size - n}) {
                    byte[] want = seedMemory(mem, size);
                    expect((long) copy.invokeExact(mem + d, mem + 11), mem + d);
                    System.arraycopy(want, 11, want, d, n);
                    bytesEqual(mem, want);
                    expect((long) fill.invokeExact(mem + d), mem + d);
                    Arrays.fill(want, d, d + n, (byte) (n * 127 + 255));
                    bytesEqual(mem, want);
                }

                seedMemory(mem, size);
                long right = mem + size - n;
                for (int k = 0; k < n; k++)
                    NativeMemory.store(right + k, NativeMemory.load(mem + k, 1), 1);
                expect((long) cmp.invokeExact(mem, right), 0);
                expect((long) cmp.invokeExact(mem, mem), 0);
                for (int k = 0; k < n; k++) {
                    long expected = NativeMemory.load(mem + k, 1);
                    NativeMemory.store(right + k, expected ^ 128, 1);
                    expect((long) cmp.invokeExact(mem, right), 1);
                    expect((long) cmp.invokeExact(right, mem), 1);
                    NativeMemory.store(right + k, expected, 1);
                }
            }

            // Place the destination before, after, on or between the inputs.
            for (int op = 0; op < 3; op++) {
                MethodHandle vec = fn("Vec" + op, 3);
                for (int d = 0; d < 40; ++d)
                    for (int r = 9; r <= 24; ++r) {
                        byte[] want = seedMemory(mem, 64), saved = want.clone();
                        for (int i = 0; i < 16; ++i) {
                            int a = saved[11 + i], b = saved[r + i];
                            want[d + i] = (byte) (op == 0 ? a & b : op == 1 ? a | b : a ^ b);
                        }
                        expect((long) vec.invokeExact(mem + d, mem + 11, mem + r), mem + d);
                        bytesEqual(mem, want);
                    }
            }
        } finally {
            NativeMemory.free(mem);
        }
        for (String op : new String[] {"Fill", "Copy", "Cmp", "Vec", "Oversized"}) {
            MethodHandle local = fn("Local" + op, 3);
            int arity = op.equals("Vec") ? 3 : op.equals("Copy") || op.equals("Cmp") ? 2 : 1;
            for (int i = -1; i < arity; ++i) {
                long a = i == 0 ? 1 : 0, b = i == 1 ? 1 : 0, c = i == 2 ? 1 : 0;
                boolean reject = i >= 0 || op.equals("Oversized");
                try {
                    long result = (long) local.invokeExact(a, b, c);
                    if (reject)
                        throw new AssertionError(op + ": frame overrun was accepted");
                    expect(result, 3);
                } catch (IndexOutOfBoundsException expected) {
                    if (!reject)
                        throw expected;
                    ++checks;
                }
            }
        }
    }

    private static void mixedAccess(long mem) {
        int[] widths = {1, 1, 2, 2, 4, 4, 8, 8, 4, 8};
        for (int i = 0; i < 8; i++) {
            long src = mem + 8 + i, dst = mem + 24 + i;
            // Finite as float or double in native byte order.
            putBytes(src, 0x8899aabbccddeeffL, 8);
            NativeMemory.setSmall(dst, 0x55, 80);
            expect(MixedAccess.apply(src, dst), 0x8899aabbccddeeffL);
            for (int n = 0; n < widths.length; n++)
                for (int b = 0; b < 8; b++)
                    expect(NativeMemory.load(dst + 8 * n + b, 1),
                            b < widths[n] ? NativeMemory.load(src + b, 1) : 0x55);
        }
        try {
            MixedAccess.apply(0, mem + 16);
            throw new AssertionError("null load accepted");
        } catch (IllegalArgumentException expected) {
            ++checks;
        }
        try {
            MixedAccess.apply(mem + 8, 0);
            throw new AssertionError("null store accepted");
        } catch (IllegalArgumentException expected) {
            ++checks;
        }
    }

    public static void main(String[] args) throws Throwable {
        bulk();
        long mem = NativeMemory.allocate(128);
        try {
            mixedAccess(mem);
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
                if (Float.isNaN(Float.intBitsToFloat(fa)))
                    fa |= 0x00400000;
                if (Float.isNaN(Float.intBitsToFloat(fb)))
                    fb |= 0x00400000;
                if (i < 8) {
                    fa = 0x80000000;
                    fb = 0x7fc7442f;
                }
                putBytes(src, fa, 4);
                guards(dst, 4);
                expect(Float.floatToRawIntBits(Float32.apply(src, dst, Float.intBitsToFloat(fb))), fa);
                checkBytes(dst, 4, fb);

                if (Double.isNaN(Double.longBitsToDouble(a)))
                    a |= 0x0008000000000000L;
                if (Double.isNaN(Double.longBitsToDouble(b)))
                    b |= 0x0008000000000000L;
                if (i < 8) {
                    a = 0x7ffc0123456789abL;
                    b = 0x8000000000000000L;
                }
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
