package air.runtime;

import java.lang.reflect.Field;
import java.nio.ByteOrder;
import java.util.Arrays;
import sun.misc.Unsafe;

/**
 * Runtime for AIR's opt-in JVM native-memory target. Addresses must refer
 * to live, app-owned off-heap memory with enough bytes for each access.
 * Apart from rejecting null, this class cannot check pointer provenance,
 * bounds, lifetime, or whether the memory is writable.
 */
public final class NativeMemory {
    private static final Unsafe MEMORY = findUnsafe();
    private static final boolean LITTLE_ENDIAN = ByteOrder.nativeOrder() == ByteOrder.LITTLE_ENDIAN;
    private static final int WIDTH_MASK = 0x0f;
    private static final int SIGNED = 0x10;
    private static final int FLOAT_BITS = 0x20;

    private NativeMemory() {
    }

    private static Unsafe findUnsafe() {
        try {
            Field field = Unsafe.class.getDeclaredField("theUnsafe");
            field.setAccessible(true);
            return (Unsafe) field.get(null);
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    /** Allocate uninitialized off-heap memory. Free the returned address once. */
    public static long allocate(long bytes) {
        if (bytes <= 0)
            throw new IllegalArgumentException("Expected a positive allocation size");
        return MEMORY.allocateMemory(bytes);
    }

    /** Free a live base address returned by allocate, not an interior pointer. */
    public static void free(long addr) {
        requireAddress(addr);
        MEMORY.freeMemory(addr);
    }

    // Reuse only the thread's metadata, never the native allocations. Each
    // live entry is [raw allocation, first accessible byte, byte count].
    private static final class FrameStack {
        private static final int WORDS = 3;
        private long[] entries = new long[8 * WORDS];
        private int used;

        void push(long raw, long first, long size) {
            if (used == entries.length)
                entries = Arrays.copyOf(entries, Math.multiplyExact(used, 2));
            entries[used] = raw;
            entries[used + 1] = first;
            entries[used + 2] = size;
            used += WORDS;
        }

        boolean pop(long raw) {
            if (used == 0 || entries[used - WORDS] != raw)
                return false;
            used -= WORDS;
            return true;
        }

        long remaining(long pointer) {
            for (int i = used - WORDS; i >= 0; i -= WORDS) {
                long offset = pointer - entries[i + 1];
                long size = entries[i + 2];
                if (Long.compareUnsigned(offset, size) < 0)
                    return size - offset;
            }
            return -1;
        }
    }

    private static final ThreadLocal<FrameStack> FRAMES = new ThreadLocal<>();

    /** Allocate the emitter's 16-byte aligned, thread-owned guest frame. */
    public static long allocateFrame(long size, long padding) {
        if (size <= 0 || padding < 0)
            throw new IllegalArgumentException("Invalid guest frame");
        long space = Math.addExact(Math.addExact(size, padding), 15);
        long address = allocate(space);
        try {
            var stack = FRAMES.get();
            if (stack == null) {
                stack = new FrameStack();
                FRAMES.set(stack);
            }
            stack.push(address, ((address + 15) & ~15L) + padding, size);
            return address;
        } catch (RuntimeException | Error failure) {
            free(address);
            throw failure;
        }
    }

    /** Retire the frame before freeing its memory, including on exceptional return. */
    public static void freeFrame(long raw) {
        var stack = FRAMES.get();
        if (stack == null || !stack.pop(raw))
            throw new IllegalStateException("Guest frames must close in allocation order");
        free(raw);
        // Don't retain a deep recursion's high-water mark on a long-lived worker.
        if (stack.used == 0 && stack.entries.length > 256 * FrameStack.WORDS)
            FRAMES.remove();
    }

    /** Remaining live bytes on this thread, or -1 outside its emitted guest frames. */
    public static long frameBytesRemaining(long pointer) {
        var stack = FRAMES.get();
        return stack == null ? -1 : stack.remaining(pointer);
    }

    public static byte[] readFrame(long pointer, int count) {
        if (count < 0 || frameBytesRemaining(pointer) < count)
            throw new IndexOutOfBoundsException("Read is outside a live guest frame");
        byte[] copy = new byte[count];
        for (int i = 0; i < count; i++)
            copy[i] = MEMORY.getByte(pointer + i);
        return copy;
    }

    /** Copy one NUL-terminated string without reading past a live frame. */
    public static byte[] readFrameCString(long pointer, int max) {
        long left = frameBytesRemaining(pointer);
        if (left < 0 || max < 0)
            throw new IllegalArgumentException("Invalid guest frame string");
        int limit = (int) Math.min(left, max);
        for (int i = 0; i < limit; i++)
            if (MEMORY.getByte(pointer + i) == 0)
                return readFrame(pointer, i);
        throw new IllegalArgumentException("Unterminated guest frame string");
    }

    public static void writeFrame(long pointer, byte[] source, int count) {
        if (count < 0 || count > source.length || frameBytesRemaining(pointer) < count)
            throw new IndexOutOfBoundsException("Write is outside a live guest frame");
        for (int i = 0; i < count; i++)
            MEMORY.putByte(pointer + i, source[i]);
    }

    // Typed entry points for emitted code. Unsafe's typed accesses require
    // alignment; the slow paths touch only the requested bytes, in native order.
    private static long loadUnaligned(long addr, int width) {
        long bits = 0;
        for (int i = 0; i < width; ++i)
            bits |= Byte.toUnsignedLong(MEMORY.getByte(addr + i)) << shift(i, width);
        return bits;
    }

    private static void storeUnaligned(long addr, long bits, int width) {
        for (int i = 0; i < width; ++i)
            MEMORY.putByte(addr + i, (byte) (bits >>> shift(i, width)));
    }

    public static long loadI8(long addr) {
        requireAddress(addr);
        return MEMORY.getByte(addr);
    }

    public static long loadI16(long addr) {
        requireAddress(addr);
        return (addr & 1) == 0 ? MEMORY.getShort(addr) : (short) loadUnaligned(addr, 2);
    }

    public static long loadI32(long addr) {
        requireAddress(addr);
        return (addr & 3) == 0 ? MEMORY.getInt(addr) : (int) loadUnaligned(addr, 4);
    }

    public static long load64(long addr) {
        requireAddress(addr);
        return (addr & 7) == 0 ? MEMORY.getLong(addr) : loadUnaligned(addr, 8);
    }

    public static long loadU8(long addr) {
        return loadI8(addr) & 0xffL;
    }

    public static long loadU16(long addr) {
        return loadI16(addr) & 0xffffL;
    }

    public static long loadU32(long addr) {
        return loadI32(addr) & 0xffffffffL;
    }

    public static float loadF32(long addr) {
        return Float.intBitsToFloat((int) loadI32(addr));
    }

    public static double loadF64(long addr) {
        return Double.longBitsToDouble(load64(addr));
    }

    public static void store8(long addr, long bits) {
        requireAddress(addr);
        MEMORY.putByte(addr, (byte) bits);
    }

    public static void store16(long addr, long bits) {
        requireAddress(addr);
        if ((addr & 1) == 0)
            MEMORY.putShort(addr, (short) bits);
        else
            storeUnaligned(addr, bits, 2);
    }

    public static void store32(long addr, long bits) {
        requireAddress(addr);
        if ((addr & 3) == 0)
            MEMORY.putInt(addr, (int) bits);
        else
            storeUnaligned(addr, bits, 4);
    }

    public static void store64(long addr, long bits) {
        requireAddress(addr);
        if ((addr & 7) == 0)
            MEMORY.putLong(addr, bits);
        else
            storeUnaligned(addr, bits, 8);
    }

    public static void storeF32(long addr, float value) {
        store32(addr, Float.floatToRawIntBits(value));
    }

    public static void storeF64(long addr, double value) {
        store64(addr, Double.doubleToRawLongBits(value));
    }

    /** Generic ABI for existing classes and callers with a dynamic mode. */
    public static long load(long addr, int mode) {
        boolean signed = (mode & SIGNED) != 0;
        switch (checkedWidth(mode, false)) {
            case 1:
                return signed ? loadI8(addr) : loadU8(addr);
            case 2:
                return signed ? loadI16(addr) : loadU16(addr);
            case 4:
                return signed ? loadI32(addr) : loadU32(addr);
            case 8:
                return load64(addr);
            default:
                throw new AssertionError();
        }
    }

    /** Store the low width bytes in native order. Floats arrive as raw bits. */
    public static void store(long addr, long bits, int mode) {
        switch (checkedWidth(mode, true)) {
            case 1:
                store8(addr, bits);
                return;
            case 2:
                store16(addr, bits);
                return;
            case 4:
                store32(addr, bits);
                return;
            case 8:
                store64(addr, bits);
                return;
            default:
                throw new AssertionError();
        }
    }

    /**
     * AIR bit test/set/reset/complement, returning the previous bit (0 or 1).
     * Bit indices are signed. The base can be unaligned (e.g. a packed
     * HolyC field). For a locked mutation the caller must keep the entire
     * naturally aligned 32-bit word containing the selected byte live.
     */
    public static long bitOp(long addr, long bit, int mode) {
        return bitOpImpl(addr, bit, mode, 0, 0);
    }

    /** Copy packed HolyC words out of the emitter's live private frame.
     * The caller may retain the array after the generated method returns. */
    public static long[] copyFrameArgs(long count, long argv, long base, long size) {
        if (count < 0 || count > 256 || size < 0 || count * 8 > size
                || Long.compareUnsigned(argv - base, size - count * 8) > 0)
            throw new IndexOutOfBoundsException("Packed JVM arguments exceed the private frame");
        long[] words = new long[(int) count];
        for (int i = 0; i < words.length; i++)
            words[i] = load(argv + i * 8L, 8);
        return words;
    }

    /** Same operation with an emitter-owned private frame's checked extent. */
    public static long bitOpFrame(long addr, long bit, int mode, long frame, long bytes) {
        if (bytes <= 0)
            throw new IllegalArgumentException("Invalid JVM bit operation frame");
        return bitOpImpl(addr, bit, mode, frame, bytes);
    }

    private static long bitOpImpl(long addr, long bit, int mode, long frame, long bytes) {
        if ((mode & ~7) != 0)
            throw new IllegalArgumentException("Invalid AIR bit operation");
        int kind = mode >>> 1;
        // A test never takes LOCK: the x64 backend emits plain BT in either mode.
        boolean locked = kind != 0 && (mode & 1) != 0;
        long selected = addr + (bit >> 3);
        long access = locked ? selected & ~3L : selected;
        int width = locked ? 4 : 1;
        if (bytes != 0 && (bytes < width || Long.compareUnsigned(access - frame, bytes - width) > 0))
            throw new IndexOutOfBoundsException("AIR bit operation exceeds the private frame");
        requireAddress(access);
        int lane = (int) bit & 7;
        if (!locked) {
            int mask = 1 << lane;
            int old = Byte.toUnsignedInt(MEMORY.getByte(access));
            if (kind != 0)
                MEMORY.putByte(access, (byte) changeBit(old, mask, kind));
            return (old & mask) == 0 ? 0 : 1;
        }

        // Real atomic word accesses with volatile semantics, not an ordinary
        // read followed by a write or a JVM-local mutex. Pick the mask in
        // native byte order and preserve every other bit of the CAS word.
        int mask = 1 << (shift((int) (selected & 3), 4) + lane);
        int old;
        do {
            old = MEMORY.getIntVolatile(null, access);
        } while (!MEMORY.compareAndSwapInt(null, access, old, changeBit(old, mask, kind)));
        return (old & mask) == 0 ? 0 : 1;
    }

    private static int changeBit(int old, int mask, int kind) {
        switch (kind) {
            case 1:
                return old | mask;
            case 2:
                return old & ~mask;
            case 3:
                return old ^ mask;
            default:
                throw new AssertionError(kind);
        }
    }

    /* Internal: a StaticData owner already allocated and validated this extent. */
    static void clear(long addr, long bytes) {
        MEMORY.setMemory(addr, bytes, (byte) 0);
    }

    private static void smallSize(int n) {
        if (n < 1 || n > 128)
            throw new IllegalArgumentException("Expected 1..128 bytes");
    }

    /** Overlap-safe bounded copy. Never touch bytes outside the two operands. */
    public static void copySmall(long dst, long src, int n) {
        smallSize(n);
        requireAddress(dst);
        requireAddress(src);
        if (Long.compareUnsigned(dst, src) > 0) {
            for (int i = n - 1; i >= 0; --i)
                MEMORY.putByte(dst + i, MEMORY.getByte(src + i));
        } else {
            for (int i = 0; i < n; ++i)
                MEMORY.putByte(dst + i, MEMORY.getByte(src + i));
        }
    }

    public static void setSmall(long dst, int value, int n) {
        smallSize(n);
        if ((value & ~255) != 0)
            throw new IllegalArgumentException("Expected an unsigned byte");
        requireAddress(dst);
        MEMORY.setMemory(dst, n, (byte) value);
    }

    /** AIR uses equality, not libc ordering. Consume the full input on mismatch. */
    public static long compareSmall(long lhs, long rhs, int n) {
        smallSize(n);
        requireAddress(lhs);
        requireAddress(rhs);
        int diff = 0;
        for (int i = 0; i < n; ++i)
            diff |= MEMORY.getByte(lhs + i) ^ MEMORY.getByte(rhs + i);
        return diff == 0 ? 0 : 1;
    }

    /** Snapshot both 16-byte inputs before writing even on partial overlap. */
    public static long vectorBits(long dst, long lhs, long rhs, int op) {
        requireAddress(dst);
        requireAddress(lhs);
        requireAddress(rhs);
        long a = load(lhs, 8), b = load(lhs + 8, 8);
        long c = load(rhs, 8), d = load(rhs + 8, 8);
        switch (op) {
            case 0:
                a &= c;
                b &= d;
                break;
            case 1:
                a |= c;
                b |= d;
                break;
            case 2:
                a ^= c;
                b ^= d;
                break;
            default:
                throw new IllegalArgumentException("Invalid AIR vector bit operation");
        }
        store(dst, a, 8);
        store(dst + 8, b, 8);
        return dst;
    }

    private static void requireAddress(long addr) {
        if (addr == 0)
            throw new IllegalArgumentException("Null native-memory address");
    }

    private static int shift(int i, int width) {
        return 8 * (LITTLE_ENDIAN ? i : width - 1 - i);
    }

    private static int checkedWidth(int mode, boolean store) {
        int width = mode & WIDTH_MASK;
        int validFlags = WIDTH_MASK | SIGNED | FLOAT_BITS;
        boolean floating = (mode & FLOAT_BITS) != 0;
        boolean signed = (mode & SIGNED) != 0;
        if ((mode & ~validFlags) != 0 || (width != 1 && width != 2 && width != 4 && width != 8)
                || (floating && (width < 4 || signed) ) || (store && signed) ) {
            throw new IllegalArgumentException("Invalid AIR native-memory mode: " + mode);
        }
        return width;
    }
}
