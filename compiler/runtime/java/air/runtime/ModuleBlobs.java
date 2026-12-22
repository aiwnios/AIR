package air.runtime;

import java.lang.ref.Cleaner;
import java.lang.ref.Reference;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;

/** Native data explicitly embedded by trusted AIR modules. Keep a strong reference
 * to the generated Class as long as any of its escaped raw pointers are in use. */
public final class ModuleBlobs {
    private ModuleBlobs() {
    }

    private static final long LIMIT = 64L << 20;
    private static final Cleaner cleaner = Cleaner.create();
    private static final ClassValue<State> states = new ClassValue<>() {
        @Override
        protected State computeValue(Class<?> owner) {
            var state = new State();
            cleaner.register(owner, state.data::close);
            return state;
        }
    };

    private record Entry(long address, int size) {}

    private static final class Snapshot {
        static final Snapshot EMPTY = new Snapshot(new Entry[0], 0, 0);
        final Entry[] entries;
        final long minAddress;
        final long maxEnd;

        Snapshot(Entry[] entries, long minAddress, long maxEnd) {
            this.entries = entries;
            this.minAddress = minAddress;
            this.maxEnd = maxEnd;
        }

        Entry find(long address) {
            if (entries.length == 0
                    || Long.compareUnsigned(address, minAddress) < 0
                    || Long.compareUnsigned(address, maxEnd) >= 0)
                return null;
            int lo = 0, hi = entries.length - 1;
            while (lo <= hi) {
                int mid = (lo + hi) >>> 1;
                Entry e = entries[mid];
                long off = address - e.address;
                if (Long.compareUnsigned(off, e.size) < 0)
                    return e;
                if (Long.compareUnsigned(address, e.address) < 0)
                    hi = mid - 1;
                else
                    lo = mid + 1;
            }
            return null;
        }
    }

    private static final class State {
        final StaticData data = new StaticData(LIMIT);
        final Map<Integer, Entry> values = new HashMap<>();
        volatile Snapshot snapshot = Snapshot.EMPTY;

        synchronized long address(int index, String hex, int alignment) {
            Entry old = values.get(index);
            if (old != null)
                return old.address;
            int n = hex.length();
            if (index < 0 || n < 2 || n > 65534 || (n & 1) != 0)
                throw new IllegalArgumentException("Invalid AIR blob payload");
            byte[] bytes = new byte[n / 2];
            for (int i = 0; i < bytes.length; i++) {
                int a = Character.digit(hex.charAt(2 * i), 16);
                int b = Character.digit(hex.charAt(2 * i + 1), 16);
                if (a < 0 || b < 0)
                    throw new IllegalArgumentException("Invalid AIR blob encoding");
                bytes[i] = (byte) ((a << 4) | b);
            }
            long address = data.blob(bytes, alignment);
            Entry added = new Entry(address, bytes.length);
            values.put(index, added);
            publish(added);
            return address;
        }

        private void publish(Entry added) {
            Snapshot prev = snapshot;
            Entry[] old = prev.entries;
            Entry[] next = new Entry[old.length + 1];
            int pos = 0;
            while (pos < old.length && Long.compareUnsigned(old[pos].address, added.address) < 0)
                pos++;
            System.arraycopy(old, 0, next, 0, pos);
            next[pos] = added;
            System.arraycopy(old, pos, next, pos + 1, old.length - pos);
            long min = old.length == 0 ? added.address : next[0].address;
            long addedEnd = added.address + added.size;
            long max = old.length == 0 || Long.compareUnsigned(addedEnd, prev.maxEnd) > 0 ? addedEnd : prev.maxEnd;
            snapshot = new Snapshot(next, min, max);
        }

        byte[] readBytes(long address, int size) {
            if (size < 0)
                throw new IllegalArgumentException("Invalid blob copy length");
            Entry entry = snapshot.find(address);
            if (entry == null)
                return null;
            long offset = address - entry.address;
            if (size > entry.size - (int) offset)
                throw new IndexOutOfBoundsException("Copy exceeds AIR blob");
            byte[] result = new byte[size];
            for (int i = 0; i < size; i++)
                result[i] = (byte) NativeMemory.loadU8(address + i);
            return result;
        }

        byte[] readCString(long address) {
            Entry entry = snapshot.find(address);
            if (entry == null)
                return null;
            int available = entry.size - (int) (address - entry.address);
            for (int n = 0; n < available; n++) {
                if (NativeMemory.loadU8(address + n) != 0)
                    continue;
                byte[] result = new byte[n + 1];
                for (int i = 0; i < n; i++)
                    result[i] = (byte) NativeMemory.loadU8(address + i);
                return result;
            }
            throw new IllegalArgumentException("Unterminated C string in AIR module blob");
        }

        int cStringLength(long address) {
            Entry entry = snapshot.find(address);
            if (entry == null)
                return -1;
            int available = entry.size - (int) (address - entry.address);
            for (int n = 0; n < available; n++)
                if (NativeMemory.loadU8(address + n) == 0)
                    return n;
            throw new IllegalArgumentException("Unterminated C string in AIR module blob");
        }

        boolean mayContain(long address) {
            Snapshot snap = snapshot;
            return snap.entries.length != 0
                    && Long.compareUnsigned(address, snap.minAddress) >= 0
                    && Long.compareUnsigned(address, snap.maxEnd) < 0;
        }
    }

    /** Called only by emitted bytecode, once per use; allocation is lazy and shared. */
    public static long address(Class<?> owner, int index, String hex, int alignment) {
        try {
            return states.get(owner).address(index, hex, alignment);
        } finally {
            Reference.reachabilityFence(owner);
        }
    }

    /** Copy exactly size bytes, including embedded NULs, from this owner's live blob. */
    public static byte[] readBytes(Class<?> owner, long address, int size) {
        try {
            return states.get(owner).readBytes(address, size);
        } finally {
            Reference.reachabilityFence(owner);
        }
    }

    /** Copy one C string including NUL, or return null if outside this Class's known blobs.
     * The embedding must not concurrently mutate the source bytes during the copy. */
    public static byte[] readCString(Class<?> owner, long address) {
        try {
            return states.get(owner).readCString(address);
        } finally {
            Reference.reachabilityFence(owner);
        }
    }

    /** Return the length of a NUL-terminated C string in this Class's blobs, or -1 if outside. */
    public static int cStringLength(Class<?> owner, long address) {
        try {
            return states.get(owner).cStringLength(address);
        } finally {
            Reference.reachabilityFence(owner);
        }
    }

    /** Fast range check: false guarantees address is not in any blob of owner. */
    public static boolean mayContain(Class<?> owner, long address) {
        try {
            return states.get(owner).mayContain(address);
        } finally {
            Reference.reachabilityFence(owner);
        }
    }
}
