package air.runtime;

import java.lang.ref.Cleaner;
import java.lang.ref.Reference;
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

    private static final class State {
        final StaticData data = new StaticData(LIMIT);
        final Map<Integer, Entry> values = new HashMap<>();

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
            values.put(index, new Entry(address, bytes.length));
            return address;
        }

        synchronized byte[] readBytes(long address, int size) {
            if (size < 0)
                throw new IllegalArgumentException("Invalid blob copy length");
            for (Entry entry : values.values()) {
                long offset = address - entry.address;
                if (Long.compareUnsigned(offset, entry.size) >= 0)
                    continue;
                if (size > entry.size - (int) offset)
                    throw new IndexOutOfBoundsException("Copy exceeds AIR blob");
                byte[] result = new byte[size];
                for (int i = 0; i < size; i++)
                    result[i] = (byte) NativeMemory.load(address + i, 1);
                return result;
            }
            return null;
        }

        synchronized byte[] readCString(long address) {
            for (Entry entry : values.values()) {
                long offset = address - entry.address;
                if (Long.compareUnsigned(offset, entry.size) >= 0)
                    continue;
                int available = entry.size - (int) offset;
                for (int n = 0; n < available; n++) {
                    if (NativeMemory.load(address + n, 1) != 0)
                        continue;
                    byte[] result = new byte[n + 1];
                    for (int i = 0; i < n; i++)
                        result[i] = (byte) NativeMemory.load(address + i, 1);
                    return result;
                }
                throw new IllegalArgumentException("Unterminated C string in AIR module blob");
            }
            return null;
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
}
