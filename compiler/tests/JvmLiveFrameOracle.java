import air.runtime.NativeMemory;
import java.util.Arrays;
import java.util.concurrent.FutureTask;

/** Verify the bounded host view of the actual native backing of Java-emitted frames. */
public final class JvmLiveFrameOracle {
    private static void same(long actual, long expected) {
        if (actual != expected)
            throw new AssertionError(actual + " != " + expected);
    }

    private static void denied(Runnable action) {
        try {
            action.run();
            throw new AssertionError("Unexpected frame access");
        } catch (IndexOutOfBoundsException | IllegalStateException expected) {
        }
    }

    private static void checkGrowth() {
        long[] raw = new long[257];
        int depth = 0;
        try {
            for (int i = 0; i < raw.length; i++) {
                raw[i] = NativeMemory.allocateFrame(i + 1, i % 17);
                depth++;
            }
            denied(() -> NativeMemory.freeFrame(raw[0]));
            for (int i = 0; i < depth; i++) {
                long base = ((raw[i] + 15) & ~15L) + i % 17;
                same(NativeMemory.frameBytesRemaining(base - 1), -1);
                same(NativeMemory.frameBytesRemaining(base), i + 1);
                same(NativeMemory.frameBytesRemaining(base + i), 1);
                same(NativeMemory.frameBytesRemaining(base + i + 1), -1);
            }
            try {
                NativeMemory.allocateFrame(Long.MAX_VALUE, 0);
                throw new AssertionError("Expected allocation size overflow");
            } catch (ArithmeticException expected) {
            }
        } finally {
            while (depth > 0) {
                int i = --depth;
                NativeMemory.freeFrame(raw[i]);
                same(NativeMemory.frameBytesRemaining(((raw[i] + 15) & ~15L) + i % 17), -1);
            }
        }
        denied(() -> NativeMemory.freeFrame(raw[0]));
    }

    public static void main(String[] args) throws Exception {
        checkGrowth();
        long outer = NativeMemory.allocateFrame(16, 3), base = ((outer + 15) & ~15L) + 3;
        try {
            same(NativeMemory.frameBytesRemaining(base), 16);
            same(NativeMemory.frameBytesRemaining(base - 1), -1);
            same(NativeMemory.frameBytesRemaining(base + 16), -1);
            NativeMemory.writeFrame(base, new byte[] {65, 73, 82, 0}, 4);
            if (!Arrays.equals(NativeMemory.readFrameCString(base, 4), new byte[] {65, 73, 82}))
                throw new AssertionError("NUL copy mismatch");
            denied(() -> NativeMemory.readFrame(base + 15, 2));
            denied(() -> NativeMemory.writeFrame(base + 15, new byte[2], 2));
            long inner = NativeMemory.allocateFrame(8, 0), innerBase = (inner + 15) & ~15L;
            try {
                same(NativeMemory.frameBytesRemaining(base + 1), 15);
                same(NativeMemory.frameBytesRemaining(innerBase), 8);
                denied(() -> NativeMemory.freeFrame(outer));
                FutureTask<Long> other = new FutureTask<>(() -> {
                    long local = NativeMemory.allocateFrame(5, 0);
                    try {
                        denied(() -> NativeMemory.freeFrame(inner));
                        same(NativeMemory.frameBytesRemaining((local + 15) & ~15L), 5);
                        return NativeMemory.frameBytesRemaining(innerBase);
                    } finally {
                        NativeMemory.freeFrame(local);
                    }
                });
                new Thread(other).start();
                same(other.get(), -1);
            } finally {
                NativeMemory.freeFrame(inner);
            }
            same(NativeMemory.frameBytesRemaining(innerBase), -1);
        } finally {
            NativeMemory.freeFrame(outer);
        }
        same(NativeMemory.frameBytesRemaining(base), -1);
        System.out.println("AIR JVM: live frame bounds, nesting, thread scope and retirement passed");
    }
}
