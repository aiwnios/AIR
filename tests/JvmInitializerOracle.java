import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;

public final class JvmInitializerOracle {
    private static final long SEED = 0x8123fedcba094536L;

    public static void main(String[] args) throws Exception {
        long expected = SEED;
        for (int i = 0; i < 22001; i++) {
            switch ((i ^ (i >> 3) ^ (i >> 7)) % 3) {
                case 0:
                    expected = expected * 39 + 5;
                    break;
                case 1:
                    expected = expected * 17 + 2;
                    break;
                default:
                    expected = expected * 29 + 7;
            }
        }

        // Class loading and reflection alone do not initialize the class.
        Class<?> ordered = Class.forName("Ordered", false, JvmInitializerOracle.class.getClassLoader());
        int chunks = 0;
        for (Method method : ordered.getDeclaredMethods()) {
            if (method.isSynthetic()) {
                int flags = method.getModifiers();
                if (!Modifier.isPrivate(flags) || !Modifier.isStatic(flags))
                    throw new AssertionError("exposed initializer helper");
                chunks++;
            }
        }
        if (chunks < 2)
            throw new AssertionError("initializers were not split");

        // Several threads race to trigger first active use of the class.
        ExecutorService threads = Executors.newFixedThreadPool(8);
        CountDownLatch start = new CountDownLatch(1);
        try {
            List<Future<Long>> results = new ArrayList<>();
            for (int i = 0; i < 8; i++)
                results.add(threads.submit(() -> {
                    start.await();
                    return Ordered.get();
                }));
            start.countDown();
            for (Future<Long> result : results) {
                if (result.get() != expected)
                    throw new AssertionError("unordered or repeated initialization");
            }
        } finally {
            threads.shutdownNow();
        }

        if (Ordered.get() != expected || Ordered.count() != 17 + 22001 || Legacy.get() != SEED
                || Legacy.count() != 17 || ManyFields.last() != 20000 * 39L + 5)
            throw new AssertionError("once, old API, or field-before-callback behavior");
        try {
            Failing.get();
            throw new AssertionError("initializer exception was hidden");
        } catch (ExceptionInInitializerError e) {
            if (!(e.getCause() instanceof IllegalStateException))
                throw e;
        }
        try {
            Failing.get();
            throw new AssertionError("erroneous class was initialized again");
        } catch (NoClassDefFoundError expectedAgain) {
        }
        System.out.println("22,001 ordered callbacks; 10,000 fields before callbacks; "
                + "once across eight threads; exceptions preserved");
    }
}
