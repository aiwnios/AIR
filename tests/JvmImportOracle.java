import fixtures.TaskHooks;

public final class JvmImportOracle {
    public static void main(String[] args) {
        if (TaskHooks.boots != 0 || Linked.data() != 0 || TaskHooks.boots != 1)
            throw new AssertionError("ordered initializer import");
        for (long i = 0; i < 2048; i++) {
            long task = (i << 36) + 487;
            if (Linked.task(task, i) != task || Linked.data() != TaskHooks.data
                    || Linked.code() != TaskHooks.code || TaskHooks.boots != 1 || TaskHooks.complete != i + 1)
                throw new AssertionError("TaskInit dependency projection");
            if (Double.doubleToRawLongBits(Linked.math(0x862379ac567fa9L, -0.0f, 9.5)) != 0x8000000000000000L)
                throw new AssertionError("double result carrier");
        }
        try {
            Missing.math(0, 0, 0);
            throw new AssertionError("missing import was not linked by the JVM");
        } catch (NoSuchMethodError expected) {
        }
        System.out.println("2,048 TaskInit-shaped dependency projections and mixed-carrier shims verified");
    }
}
