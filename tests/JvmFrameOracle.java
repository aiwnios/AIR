import air.runtime.NativeMemory;

class JvmFrameOracle {
    public static void main(String[] args) {
        long helpers = java.util.Arrays.stream(FrameRegions.class.getDeclaredMethods())
                .filter(m -> m.isSynthetic() && java.lang.reflect.Modifier.isPrivate(m.getModifiers()))
                .count();
        if (helpers < 2) throw new AssertionError("large frame not outlined");
        for (int i = 0; i < 100; ++i) {
            if (FrameRegions.calc(1, 0) != 42 + 3 * 40 || FrameRegions.calc(0, 1) != 42 + 20 * 40 ||
                FrameRegions.calc(0, 2) != (42 + 13 * 40) / 2 + 7 * 40)
                throw new AssertionError("incorrect region exit or shared frame");
            try {
                FrameRegions.calc(0, 0);
                throw new AssertionError("missing exception inside outlined helper");
            } catch (ArithmeticException expected) {}
        }
        long ptr = NativeMemory.allocate(8);
        try {
            NativeMemory.store(ptr, 222, 8);
            for (int i = 0; i < 1000; ++i) {
                for (int n = 0; n <= 11; ++n) {
                    if (FrameLoop.sum(n) != 9L * n + 3L * n * (n - 1) / 2)
                        throw new AssertionError("frame array and pointer loop, n=" + n);
                }
                try {
                    FrameLoop.sum(12); // last access straddles the logical limit
                    throw new AssertionError("frame bounds check missing");
                } catch (IndexOutOfBoundsException expected) {}
                if (FrameMixed.calc(ptr, 3) != 74)
                    throw new AssertionError("raw caller pointer or positive scratch");
                try {
                    FrameMixed.calc(ptr, 0);
                    throw new AssertionError("expected division exception");
                } catch (ArithmeticException expected) {}
            }
            if (NativeMemory.load(ptr, 8) != 222)
                throw new AssertionError("caller-owned memory changed or freed");
        } finally {
            NativeMemory.free(ptr);
        }
        System.out.println("15,000 guarded-frame and raw-caller-pointer checks passed");
    }
}
