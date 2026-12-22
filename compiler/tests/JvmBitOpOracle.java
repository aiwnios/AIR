import air.runtime.NativeMemory;
import java.nio.ByteOrder;
import java.util.Random;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.function.LongBinaryOperator;

public final class JvmBitOpOracle {
    private static final LongBinaryOperator[] OPS = {Test::apply, TestFlag::apply, Set::apply,
            LockedSet::apply, Reset::apply, LockedReset::apply, Toggle::apply, LockedToggle::apply};

    private static void equal(long got, long expected) {
        if (got != expected)
            throw new AssertionError(got + " != " + expected);
    }

    private static void scalar(long p) {
        Random random = new Random(0x134ac099);
        byte[] expected = new byte[128];
        for (int mode = 0; mode < OPS.length; mode++) {
            random.nextBytes(expected);
            for (int i = 0; i < expected.length; i++)
                NativeMemory.store(p + i, expected[i], 1);
            for (int i = 0; i < 2048; i++) {
                int base = 64 + (i & 3);
                int bit = random.nextInt(512) - 256;
                int at = base + (bit >> 3), mask = 1 << (bit & 7), old = expected[at];
                equal(OPS[mode].applyAsLong(p + base, bit), (old & mask) == 0 ? 0 : 1);
                switch (mode >> 1) {
                    case 1:
                        expected[at] |= mask;
                        break;
                    case 2:
                        expected[at] &= ~mask;
                        break;
                    case 3:
                        expected[at] ^= mask;
                        break;
                    default:
                        break;
                }
            }
            for (int i = 0; i < expected.length; i++)
                equal(NativeMemory.load(p + i, 1), expected[i] & 255);
        }
    }

    private static void contention(long p) throws Exception {
        ExecutorService workers = Executors.newFixedThreadPool(8);
        try {
            final int[] lanes = {0, 7, 17, 26};
            int laneMask = (1 << 0) | (1 << 7) | (1 << 17) | (1 << 26);
            if (ByteOrder.nativeOrder() == ByteOrder.BIG_ENDIAN)
                laneMask = Integer.reverseBytes(laneMask);
            final long initial = Integer.toUnsignedLong(0xa5420872 & ~laneMask);
            // Each lane gets two contenders on the same naturally aligned word.
            NativeMemory.store(p, initial, 4);
            CountDownLatch start = new CountDownLatch(1);
            @SuppressWarnings("unchecked") Future<long[]>[] results = new Future[8];
            final int iterations = 20001; // odd per worker, even per lane
            for (int i = 0; i < results.length; i++) {
                final int lane = lanes[i / 2], skew = i % 4;
                results[i] = workers.submit(() -> {
                    start.await();
                    long oldOnes = 0;
                    for (int n = 0; n < iterations; n++)
                        oldOnes += LockedToggle.apply(p + skew, lane - 8L * skew);
                    return new long[] {lane, oldOnes};
                });
            }
            start.countDown();
            for (int i = 0; i < results.length; i += 2) {
                long[] a = results[i].get(), b = results[i + 1].get();
                equal(a[0], b[0]);
                equal(a[1] + b[1], iterations);
            }
            equal(NativeMemory.load(p, 4), initial);

            CountDownLatch go = new CountDownLatch(1);
            for (int i = 0; i < results.length; i++)
                results[i] = workers.submit(() -> {
                    go.await();
                    return new long[] {LockedSet.apply(p, 0)};
                });
            go.countDown();
            long previousOnes = 0;
            for (Future<long[]> result : results)
                previousOnes += result.get()[0];
            equal(previousOnes, 7);
            equal(LockedReset.apply(p, 0), 1);
            equal(LockedReset.apply(p, 0), 0);

            NativeMemory.store(p + 8, 0, 8);
            CountDownLatch spin = new CountDownLatch(1);
            for (int i = 0; i < results.length; i++)
                results[i] = workers.submit(() -> {
                    spin.await();
                    for (int n = 0; n < 2000; n++) {
                        while (LockedSet.apply(p, 0) != 0)
                            Thread.yield();
                        try {
                            NativeMemory.store(p + 8, NativeMemory.load(p + 8, 8) + 1, 8);
                        } finally {
                            equal(LockedReset.apply(p, 0), 1);
                        }
                    }
                    return new long[0];
                });
            spin.countDown();
            for (Future<long[]> result : results)
                result.get();
            equal(NativeMemory.load(p + 8, 8), 16000);
        } finally {
            workers.shutdownNow();
        }
    }

    public static void main(String[] args) throws Exception {
        long mem = NativeMemory.allocate(136);
        try {
            long base = (mem + 7) & ~7L;
            scalar(base);
            contention(base);
            equal(Frame.apply(255), 1);
            equal(Frame.apply(192), 1);
            equal(FramePacked.apply(247), 1);
            equal(FramePacked.apply(191), 1);
            try {
                FramePacked.apply(-16);
                throw new AssertionError("Broke packed private frame bounds");
            } catch (IndexOutOfBoundsException expected) {
            }
            try {
                FrameFringe.apply(-1);
                throw new AssertionError("partial frame CAS word accepted");
            } catch (IndexOutOfBoundsException expected) {
            }
            for (long bad : new long[] {-1, 256, Long.MIN_VALUE, Long.MAX_VALUE}) {
                try {
                    Frame.apply(bad);
                    throw new AssertionError("missing private frame bounds check");
                } catch (IndexOutOfBoundsException expected) {
                }
            }
        } finally {
            NativeMemory.free(mem);
        }
        System.out.println(
                "16,384 scalar bitops, 160,008 contended CAS bitops plus lock publication and guarded frames verified");
    }
}
