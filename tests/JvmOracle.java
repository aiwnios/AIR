import java.math.BigInteger;
import java.math.BigDecimal;
import java.util.Random;

/** Ordinary Java calls also verify the published static method descriptors. */
public final class JvmOracle {
    private static int checked;

    private static void eq(String what, long actual, long expected) {
        if (actual != expected)
            throw new AssertionError(what + ": got " + actual + ", expected " + expected);
        checked++;
    }

    private static BigInteger unsigned(long value) {
        BigInteger low = BigInteger.valueOf(value & Long.MAX_VALUE);
        return value < 0 ? low.setBit(63) : low;
    }

    private static long fromDouble(double value) {
        if (!(value > 0))
            return 0;
        if (value >= 0x1.0p64)
            return -1L;
        return new BigDecimal(value).toBigInteger().longValue();
    }

    private static void arithmeticTrap(String name, Runnable invoke) {
        try {
            invoke.run();
            throw new AssertionError(name + " did not throw");
        } catch (ArithmeticException expected) {
            checked++;
        }
    }

    private static void integers(long a, long b) {
        long sum = a + b;
        BigInteger ua = unsigned(a), ub = unsigned(b);
        eq("unsigned high product", HighProduct.calc(a, b), ua.multiply(ub).shiftRight(64).longValue());
        eq("u64 to f64", Double.doubleToRawLongBits(ToDouble.calc(a)),
                Double.doubleToRawLongBits(ua.doubleValue()));
        eq("i8 add", I8Add.calc(a, b), (byte) sum);
        eq("u8 add", U8Add.calc(a, b), sum & 0xffL);
        eq("i16 add", I16Add.calc(a, b), (short) sum);
        eq("u16 add", U16Add.calc(a, b), sum & 0xffffL);
        eq("i32 add", I32Add.calc(a, b), (int) sum);
        eq("u32 add", U32Add.calc(a, b), sum & 0xffffffffL);
        eq("i64 add", I64Add.calc(a, b), sum);
        eq("u64 add", U64Add.calc(a, b), sum);
        eq("signed branch join", Merge.choose(a, b), -3 * (a < b ? a + b : a - b));
        eq("unsigned comparison", UnsignedCmp.less(a, b), Long.compareUnsigned(a, b) < 0 ? 1 : 0);
        eq("signed branch", SignedGuard.calc(a, b), (short) a < (short) b ? 17 : 19);
        eq("unsigned branch", UnsignedGuard.calc(a, b), Long.compareUnsigned(a, b) <= 0 ? 17 : 19);
        eq("shared predicate", SharedGuard.calc(a, b), a < b ? 1 : 17);
        int shift = (int) b & 63;
        eq("left shift", Left.calc(a, shift), a << shift);
        eq("logical shift", Right.calc(a, shift), a >>> shift);
        eq("arithmetic shift", SignedRight.calc(a, shift), a >> shift);
        if ((byte) b != 0)
            eq("i8 quotient", I8Div.calc(a, b), (byte) ((byte) a / (byte) b));
        if ((b & 65535) != 0)
            eq("u16 quotient", U16Div.calc(a, b), (a & 65535) / (b & 65535));
        if (b != 0) {
            eq("unsigned quotient", UDiv.calc(a, b), Long.divideUnsigned(a, b));
            eq("unsigned remainder", URem.calc(a, b), Long.remainderUnsigned(a, b));
            if (a != Long.MIN_VALUE || b != -1) {
                eq("signed quotient", SDiv.calc(a, b), a / b);
                eq("signed remainder", SRem.calc(a, b), a % b);
            }
        }
    }

    private static final BigInteger U64 = BigInteger.ONE.shiftLeft(64);
    private static final BigInteger U128 = U64.shiftLeft(64).subtract(BigInteger.ONE);

    private static void limbs(long alo, long ahi, long blo, long bhi) {
        BigInteger a = unsigned(ahi).shiftLeft(64).or(unsigned(alo));
        BigInteger b = unsigned(bhi).shiftLeft(64).or(unsigned(blo));
        BigInteger sum = a.add(b).and(U128);
        BigInteger lo = sum.and(U64.subtract(BigInteger.ONE)), hi = sum.shiftRight(64);
        BigInteger shiftedHi = hi.shiftLeft(1).or(lo.shiftRight(63)).and(U64.subtract(BigInteger.ONE));
        BigInteger shiftedLo = lo.shiftLeft(1).and(U64.subtract(BigInteger.ONE));
        BigInteger mulHi = a.multiply(b).shiftRight(64).and(U64.subtract(BigInteger.ONE));
        eq("128-bit limb mix", Limb128.calc(alo, ahi, blo, bhi),
                shiftedLo.xor(shiftedHi).xor(mulHi).longValue());
    }

    public static void main(String[] args) {
        long[] edges = {Long.MIN_VALUE, Long.MIN_VALUE + 1, -0x100000001L, -0x80000000L, -32768, -129, -128,
                -1, 0, 1, 2, 7, 63, 127, 128, 255, 32767, 65535, 0x7fffffffL, 0xffffffffL, 0x100000000L,
                Long.MAX_VALUE};
        for (long a : edges) {
            eq("shl 32", LeftImm.calc(a), a << 32);
            eq("shr 65", RightImm.calc(a), a >>> 1);
            eq("sar -1", SignedRightImm.calc(a), a >> 63);
            eq("deep boolean chain", DeepGuard.calc(a), a == 0 ? 19 : 17);
            eq("wide backward branch", WideLoop.calc(a, 2), a + 11000 * 7);
            eq("many locals", Wide.calc(a, 1), a + 5500 * 7);
            eq("long forward branch", Wide.calc(a, 0), a);
            eq("mutable slot snapshot", Snapshot.calc(a, a * 5 + 2), a - (a * 5 + 2));
            for (long b : edges)
                integers(a, b);
        }
        limbs(0, 0, 0, 0);
        limbs(1, 0, 2, 0);
        limbs(-1, -1, -1, -1);
        limbs(0x123456789abcdef0L, 0x0fedcba987654321L,
                0xfedcba9876543210L, 0x123456789abcdef0L);
        Random random = new Random(0x4149524aL);
        for (int i = 0; i < 256; i++)
            integers(random.nextLong(), random.nextLong());
        arithmeticTrap("signed overflow", () -> SDiv.calc(Long.MIN_VALUE, -1));
        eq("signed remainder overflow", SRem.calc(Long.MIN_VALUE, -1), 0);
        arithmeticTrap("signed divide by zero", () -> SDiv.calc(1, 0));
        arithmeticTrap("signed remainder by zero", () -> SRem.calc(1, 0));
        arithmeticTrap("unsigned divide by zero", () -> UDiv.calc(-1, 0));
        arithmeticTrap("unsigned remainder by zero", () -> URem.calc(-1, 0));
        for (long n = -2; n < 128; n++)
            eq("loop", Sum.sum(n), n <= 0 ? 0 : n * (n + 1) / 2);
        for (long x : new long[] {Long.MIN_VALUE, -4294967301L, -4294967300L, -4294967299L, -4294967296L,
                     -4294967295L, -2, -1, 0, 1, 2, 4294967295L, 4294967296L, 4294967297L, Long.MAX_VALUE})
            eq("switch range", Switch.choose(x),
                    x >= -4294967300L && x <= -4294967296L ? 11
                            : x >= -1 && x <= 1            ? 22
                            : x == 4294967296L             ? 33
                                                           : 44);
        eq("untaken trap", Guard.guard(42), 42);
        try {
            Guard.guard(0);
            throw new AssertionError("AIR trap did not throw");
        } catch (RuntimeException expected) {
            checked++;
        }

        double[] fp = {-0.0, 0.0, -1.5, 1.5, 1.0 / 3.0, Double.MIN_VALUE, Double.MAX_VALUE, 0x1.0p63,
                0x1.0000000000001p63, 0x1.fffffffffffffp63, 0x1.0p64, Double.NEGATIVE_INFINITY,
                Double.POSITIVE_INFINITY, Double.NaN};
        for (double a : fp) {
            eq("saturating f64 to u64", FromDouble.calc(a), fromDouble(a));
            float af = (float) a;
            eq("mixed signature", Float.floatToRawIntBits(Mixed.pick(7, af, a, 7)),
                    Float.floatToRawIntBits(af));
            eq("mixed mismatch", Float.floatToRawIntBits(Mixed.pick(7, af, a, 8)), 0x80000000);
            for (double b : fp) {
                float bf = (float) b;
                eq("f32 add", Float.floatToIntBits(F32Add.calc(af, bf)), Float.floatToIntBits(af + bf));
                eq("f64 add", Double.doubleToLongBits(F64Add.calc(a, b)), Double.doubleToLongBits(a + b));
                eq("inverted f32 guard", FloatGuard.calc(af, bf), af > bf ? 17 : 19);
                eq("inverted f64 guard", DoubleGuard.calc(a, b), a < b ? 17 : 19);
                eq("ordered FP less", DoubleCmp.less(a, b), a < b ? 1 : 0);
            }
        }
        System.out.println(checked + " oracle checks passed");
    }
}
