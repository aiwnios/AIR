import air.runtime.StaticData;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Random;

public final class JvmAddressOracle {
    public static final class Provider {
        private static long base;
        private static long reloc;
        private static int bufferCalls;
        private static int cellCalls;

        public static long buffer() {
            bufferCalls++;
            return base;
        }

        public static long cell() {
            cellCalls++;
            return reloc;
        }
    }

    public static void main(String[] args) {
        try (StaticData owner = new StaticData(4096)) {
            long[] blocks = {owner.zeroed(64, 16), owner.zeroed(64, 16)};
            ByteBuffer[] oracle = {ByteBuffer.allocate(64), ByteBuffer.allocate(64)};
            for (ByteBuffer b : oracle)
                b.order(ByteOrder.nativeOrder());
            Provider.reloc = owner.cell(blocks[0]);
            Random r = new Random(0x895321);
            for (int i = 0; i < 2048; i++) {
                int which = i & 1;
                // AIR subtracts a static addend of three, then adds a dynamic
                // offset. Repoint the Java provider on every call.
                Provider.base = blocks[which] + 4;
                int off = r.nextInt(47);
                long next = r.nextLong();
                long prev = oracle[which].getLong(off + 1);
                if (Addresses.access(off, next) != prev)
                    throw new AssertionError("provider address or addend");
                oracle[which].putLong(off + 1, next);
                // Then follow a real mutable relocation cell using the second
                // provider, independently selecting a block and checking its bytes.
                int target = r.nextInt(2);
                owner.setCell(Provider.reloc, blocks[target]);
                for (int b = 0; b < 64; b++) {
                    if (Addresses.viaCell(b) != (oracle[target].get(b) & 255))
                        throw new AssertionError("relocation or neighboring bytes");
                }
            }
            if (Addresses.separate() != 0xface87119L || Provider.bufferCalls != 2048
                    || Provider.cellCalls != 2048 * 64)
                throw new AssertionError("scalar/provider binding state");
        }
        System.out.println(
                "2,048 retargeted native address writes and 131,072 relocation-byte checks passed");
    }
}
