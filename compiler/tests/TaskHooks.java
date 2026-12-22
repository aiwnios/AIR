package fixtures;

public final class TaskHooks {
    private static int stage;
    public static long task;
    public static long data, code;
    public static int boots, complete;

    public static long HeapCtrlInit(long initial, long owner, long isCode) {
        if (initial != 0 || isCode != stage || (isCode != 0 && owner != task))
            throw new AssertionError("HeapCtrlInit arguments/order");
        long token = owner ^ (isCode != 0 ? 0x4411L : 0x800000000003L);
        if (isCode == 0) {
            task = owner;
            data = token;
        } else
            code = token;
        stage++;
        return token;
    }

    public static void QueInit(long head) {
        if (stage == 0 && head == 42) {
            boots++;
            return;
        }
        if (stage != 2 || head != task + 32)
            throw new AssertionError("QueInit argument/order");
        stage = 0;
        complete++;
    }

    public static double mix(long word, float a, double b) {
        if (word != 0x862379ac567fa9L || Float.floatToRawIntBits(a) != 0x80000000 || b != 9.5)
            throw new AssertionError("mixed import carriers/ordering");
        return -0.0;
    }
}
