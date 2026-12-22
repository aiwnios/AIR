import air.runtime.NativeMemory;

class JvmFrameOracle {
    public static void main(String[] args) {
        // A leaked frame on any generated return/exception will fail this LIFO pop.
        long sentinel = NativeMemory.allocateFrame(1, 0);
        try {
            checkGeneratedFrames();
        } finally {
            NativeMemory.freeFrame(sentinel);
        }
    }

    private static void checkGeneratedFrames() {
        long helpers =
                java.util.Arrays.stream(FrameRegions.class.getDeclaredMethods())
                        .filter(m
                                -> m.isSynthetic() && java.lang.reflect.Modifier.isPrivate(m.getModifiers()))
                        .count();
        if (helpers < 2)
            throw new AssertionError("large frame not outlined");
        if (SlotRegions.class.getDeclaredMethods().length < 5)
            throw new AssertionError("switch entries or locally defined slots prevented outlining");
        if (CrossRegionLive.class.getDeclaredMethods().length != 1)
            throw new AssertionError("a region crossed a live virtual variable");
        for (long key : new long[] {-1, 0, 1, 4, 5, 6, 0x100000000L, Long.MIN_VALUE}) {
            long groups = key == 0 ? 4 : key >= 1 && key <= 4 ? 3 : key == 5 ? 2 : 1;
            long value = 42 + groups * 2 * (180 + 1 + 2);
            long extra = key ^ 0x335579abL;
            if (SlotRegions.calc(key, extra) != (key == -1 ? extra : value)
                    || CrossRegionLive.calc(key, extra) != (key == -1 ? extra : value + extra))
                throw new AssertionError("incorrect switch, live variable, or loop exit: " + key);
        }
        for (int i = 0; i < 100; ++i) {
            if (FrameRegions.calc(1, 0) != 42 + 3 * 40 || FrameRegions.calc(0, 1) != 42 + 20 * 40
                    || FrameRegions.calc(0, 2) != (42 + 13 * 40) / 2 + 7 * 40)
                throw new AssertionError("incorrect region exit or shared frame");
            try {
                FrameRegions.calc(0, 0);
                throw new AssertionError("missing exception inside outlined helper");
            } catch (ArithmeticException expected) {
            }
        }
        long ptr = NativeMemory.allocate(8);
        try {
            for (long bits : new long[] {Long.MIN_VALUE, Long.MAX_VALUE, -1, 0x1122334455667788L}) {
                NativeMemory.store(ptr, bits, 8);
                if (FrameMixed.calc(ptr, 1) != bits || FrameNegative.calc(ptr, 1) != bits
                        || FrameUnaligned.calc(ptr, 1) != bits)
                    throw new AssertionError("incorrect frame word or byte order");
            }
            try {
                FrameOverrun.calc(ptr, 1); // aligned, but one past the end
                throw new AssertionError("missing static frame bounds check");
            } catch (IndexOutOfBoundsException expected) {
            }
            NativeMemory.store(ptr, 222, 8);
            for (int i = 0; i < 1000; ++i) {
                for (int n = 0; n <= 11; ++n) {
                    if (FrameLoop.sum(n) != 9L * n + 3L * n * (n - 1) / 2)
                        throw new AssertionError("frame array and pointer loop, n=" + n);
                }
                try {
                    FrameLoop.sum(12); // last access straddles the logical limit
                    throw new AssertionError("frame bounds check missing");
                } catch (IndexOutOfBoundsException expected) {
                }
                if (FrameMixed.calc(ptr, 3) != 74)
                    throw new AssertionError("raw caller pointer or positive scratch");
                try {
                    FrameMixed.calc(ptr, 0);
                    throw new AssertionError("expected division exception");
                } catch (ArithmeticException expected) {
                }
            }
            if (NativeMemory.load(ptr, 8) != 222)
                throw new AssertionError("caller-owned memory changed or freed");
        } finally {
            NativeMemory.free(ptr);
        }
        System.out.println("15,000 guarded-frame and raw-caller-pointer checks passed");
    }
}
