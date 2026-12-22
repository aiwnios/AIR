package air.runtime;

import java.util.HashMap;
import java.util.Map;

/**
 * Java-owned native storage for a trusted generated module's bytes and
 * relocation cells. Keep this owner open until all generated users stop.
 * Operations on this owner check its lifetime; raw addresses passed to
 * generated code do not carry that check and must never be used after close.
 */
public final class StaticData implements AutoCloseable {
    private static final int MAX_ALIGNMENT = 64;
    private static final int CELL_SIZE = Long.BYTES;

    private static final class Block {
        final long rawAddress;
        final boolean cell;

        Block(long rawAddress, boolean cell) {
            this.rawAddress = rawAddress;
            this.cell = cell;
        }
    }

    private final Map<Long, Block> blocks = new HashMap<>();
    private final long limit;
    private long reserved;
    private boolean closed;

    /** Bound live native bytes, including over-allocation for alignment. */
    public StaticData(long maxBytes) {
        if (maxBytes <= 0)
            throw new IllegalArgumentException("Expected a positive static-data budget");
        limit = maxBytes;
    }

    /** Copy the exact supplied bytes; use a trailing zero explicitly for C strings. */
    public synchronized long blob(byte[] bytes, int alignment) {
        checkOpen();
        long address = allocate(bytes.length, alignment, false);
        for (int i = 0; i < bytes.length; i++)
            NativeMemory.store(address + i, bytes[i], 1);
        return address;
    }

    /** Reserve a positive byte extent, initialized to zero. */
    public synchronized long zeroed(long bytes, int alignment) {
        checkOpen();
        long address = allocate(bytes, alignment, false);
        NativeMemory.clear(address, bytes);
        return address;
    }

    /** Reserve a mutable native-order 64-bit relocation cell. */
    public synchronized long cell(long initial) {
        checkOpen();
        long address = allocate(CELL_SIZE, CELL_SIZE, true);
        NativeMemory.store(address, initial, CELL_SIZE);
        return address;
    }

    public synchronized long getCell(long cell) {
        checkCell(cell);
        return NativeMemory.load(cell, CELL_SIZE);
    }

    public synchronized void setCell(long cell, long value) {
        checkCell(cell);
        NativeMemory.store(cell, value, CELL_SIZE);
    }

    private void checkOpen() {
        if (closed)
            throw new IllegalStateException("Static data has been closed");
    }

    private void checkCell(long address) {
        checkOpen();
        Block block = blocks.get(address);
        if (block == null || !block.cell)
            throw new IllegalArgumentException("Not a relocation cell in this owner");
    }

    private long allocate(long bytes, int alignment, boolean cell) {
        if (alignment <= 0 || alignment > MAX_ALIGNMENT || (alignment & (alignment - 1)) != 0)
            throw new IllegalArgumentException("Static-data alignment must be a power of two in 1..64");
        long pad = alignment - 1;
        if (bytes <= 0 || bytes > Long.MAX_VALUE - pad)
            throw new IllegalArgumentException("Invalid static-data extent");
        long space = bytes + pad;
        if (space > limit - reserved)
            throw new IllegalStateException("Static-data budget exhausted");
        long raw = NativeMemory.allocate(space);
        if (raw == 0)
            throw new OutOfMemoryError("Static-data allocation failed");
        long address = raw + ((-raw) & pad);
        Long key = null;
        boolean owned = false;
        try {
            if (Long.compareUnsigned(raw + (space - 1), raw) < 0)
                throw new OutOfMemoryError("Static-data allocation crossed native address range");
            key = address;
            blocks.put(key, new Block(raw, cell));
            owned = true;
        } finally {
            if (!owned) {
                if (key != null)
                    blocks.remove(key);
                NativeMemory.free(raw);
            }
        }
        reserved += space;
        return address;
    }

    /** Release all blocks. The host must first quiesce every raw-pointer user. */
    @Override
    public synchronized void close() {
        if (closed)
            return;
        closed = true;
        for (Block block : blocks.values())
            NativeMemory.free(block.rawAddress);
        blocks.clear();
        reserved = 0;
    }
}
