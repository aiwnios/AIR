package air.runtime;

/** Explicit embedding bindings for AIR_SEG_LOAD. No host TLS or memory is read. */
public final class TaskContext {
    private TaskContext() {
    }

    private static final ThreadLocal<Scope> current = new ThreadLocal<>();

    /** Both offsets are the exact immediates in this module's AIR, not Java addresses. */
    public static Scope enter(long fsOffset, long fsValue, long gsOffset, long gsValue) {
        Scope next = new Scope(current.get(), fsOffset, fsValue, gsOffset, gsValue);
        current.set(next);
        return next;
    }

    private static Scope requireScope() {
        Scope s = current.get();
        if (s == null)
            throw new IllegalStateException("no AIR task context on this thread");
        return s;
    }

    /** Replace the current task slot without changing its AIR offset or any outer scope. */
    public static void setFs(long value) {
        requireScope().fsValue = value;
    }

    /** Replace the current CPU slot without changing its AIR offset or any outer scope. */
    public static void setGs(long value) {
        requireScope().gsValue = value;
    }

    /** An embedding may opt into the bound task without requiring a task scope. */
    public static long fsOrZero(long offset) {
        Scope s = current.get();
        if (s == null)
            return 0;
        if (s.fsOffset != offset)
            throw new IllegalStateException("unbound AIR task segment " + offset);
        return s.fsValue;
    }

    /** Called by emitted bytecode. A bound zero is distinct from a missing binding. */
    public static long load(int selector, long offset) {
        Scope s = requireScope();
        if (selector == 0 && offset == s.fsOffset)
            return s.fsValue;
        if (selector == 1 && offset == s.gsOffset)
            return s.gsValue;
        throw new IllegalStateException("unbound AIR segment " + selector + " offset " + offset);
    }

    public static final class Scope implements AutoCloseable {
        private final long fsOffset, gsOffset;
        private long fsValue, gsValue;
        private final Scope previous;

        private Scope(Scope previous, long fsOffset, long fsValue, long gsOffset, long gsValue) {
            this.previous = previous;
            this.fsOffset = fsOffset;
            this.fsValue = fsValue;
            this.gsOffset = gsOffset;
            this.gsValue = gsValue;
        }

        /** Restore the previous task on the same thread, in reverse order of entry. */
        @Override
        public void close() {
            if (current.get() != this)
                throw new IllegalStateException("close AIR task contexts in order on the entering thread");
            if (previous == null)
                current.remove();
            else
                current.set(previous);
        }
    }
}
