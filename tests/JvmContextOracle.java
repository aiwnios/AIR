import air.runtime.TaskContext;
import java.util.concurrent.*;

public final class JvmContextOracle {
    static void same(long got, long want) {
        if (got != want)
            throw new AssertionError(got + " != " + want);
    }

    static void missing(Runnable operation) {
        try {
            operation.run();
            throw new AssertionError("unbound or invalid context succeeded");
        } catch (IllegalStateException expected) {
        }
    }

    public static void main(String[] args) throws Exception {
        missing(TaskSlot::read);
        missing(() -> TaskContext.setFs(123));
        missing(() -> TaskContext.setGs(456));
        try (TaskContext.Scope outer = TaskContext.enter(240, 0, 248, Long.MIN_VALUE)) {
            same(TaskSlot.read(), 0);
            same(Reserve.read(), 0);
            same(CpuSlot.read(), Long.MIN_VALUE);
            missing(BothSlot::read);
            TaskContext.setFs(-1);
            TaskContext.setGs(Long.MAX_VALUE);
            same(TaskSlot.read(), -1);
            same(CpuSlot.read(), Long.MAX_VALUE);
            try (TaskContext.Scope inner = TaskContext.enter(-16, -99, 240, 7)) {
                same(Negative.read(), -99);
                same(BothSlot.read(), 7);
                TaskContext.setFs(Long.MIN_VALUE);
                TaskContext.setGs(0);
                same(Negative.read(), Long.MIN_VALUE);
                same(BothSlot.read(), 0);
                missing(TaskSlot::read);
                missing(CpuSlot::read);
                missing(outer::close);
            }
            same(TaskSlot.read(), -1);
            same(CpuSlot.read(), Long.MAX_VALUE);
            // Both a child thread and the parent change scopes while active.
            // Neither inherits or sees the other's supplied values.
            ExecutorService thread = Executors.newSingleThreadExecutor();
            CyclicBarrier barrier = new CyclicBarrier(2);
            try {
                Future<?> worker = thread.submit(() -> {
                    missing(TaskSlot::read);
                    missing(outer::close);
                    missing(() -> TaskContext.setGs(99));
                    try (TaskContext.Scope ignored = TaskContext.enter(240, 17, 248, 19)) {
                        TaskContext.setFs(23);
                        TaskContext.setGs(29);
                        barrier.await(5, TimeUnit.SECONDS);
                        same(TaskSlot.read(), 23);
                        same(CpuSlot.read(), 29);
                        barrier.await(5, TimeUnit.SECONDS);
                    }
                    missing(CpuSlot::read);
                    return null;
                });
                try (TaskContext.Scope ignored = TaskContext.enter(240, 31, 248, 37)) {
                    TaskContext.setFs(41);
                    TaskContext.setGs(43);
                    barrier.await(5, TimeUnit.SECONDS);
                    same(TaskSlot.read(), 41);
                    same(CpuSlot.read(), 43);
                    barrier.await(5, TimeUnit.SECONDS);
                }
                worker.get(5, TimeUnit.SECONDS);
                // A pooled worker can be reused without leaking its old task.
                thread.submit(() -> {
                          missing(TaskSlot::read);
                          missing(() -> TaskContext.setFs(47));
                      }).get(5, TimeUnit.SECONDS);
            } finally {
                thread.shutdownNow();
            }
            same(TaskSlot.read(), -1);
            same(CpuSlot.read(), Long.MAX_VALUE);
        }
        missing(TaskSlot::read);
        try (TaskContext.Scope ignored = TaskContext.enter(240, 3, 240, 5)) {
            same(TaskSlot.read(), 3); // same offset, different selectors
            same(BothSlot.read(), 5);
            TaskContext.setFs(7);
            same(BothSlot.read(), 5);
            TaskContext.setGs(0);
            same(TaskSlot.read(), 7);
            same(BothSlot.read(), 0);
        }
        System.out.println(
                "JVM task context: scoped reads and updates, missing slots and thread isolation passed");
    }
}
