import java.util.Arrays;

public final class PackedArgsOracle {
    private static long[] last;

    public static long collect(long tag, long[] values) {
        last = values;
        return tag ^ values.length;
    }

    public static void main(String[] args) {
        if (PackedCall.copy(2, 0x1234, -7) != (-7L ^ 2) || !Arrays.equals(last, new long[] {0x1234, -7}))
            throw new AssertionError();
        long[] retained = last;
        for (long n : new long[] {0, 1, 2}) {
            if (PackedCall.copy(n, 5, 6) != (6 ^ n)
                    || !Arrays.equals(last, Arrays.copyOf(new long[] {5, 6}, (int) n)))
                throw new AssertionError();
        }
        if (!Arrays.equals(retained, new long[] {0x1234, -7}))
            throw new AssertionError();
        for (long n : new long[] {-1, 3, 257, Long.MAX_VALUE}) {
            try {
                PackedCall.copy(n, 5, 6);
                throw new AssertionError();
            } catch (IndexOutOfBoundsException expected) {
            }
        }
        System.out.println("Packed varargs: checked copy, exact values, no private frame escape");
    }
}
