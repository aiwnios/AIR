import air.runtime.NativeMemory;
import air.runtime.StaticData;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

class JvmStaticDataOracle {
    private static int checks;

    private static void same(long got, long expected) {
        ++checks;
        if (got != expected)
            throw new AssertionError(Long.toHexString(got) + " != " + Long.toHexString(expected));
    }

    private static void reject(Runnable fn, Class<? extends RuntimeException> expected) {
        try {
            fn.run();
        } catch (RuntimeException got) {
            if (!expected.isInstance(got))
                throw got;
            ++checks;
            return;
        }
        throw new AssertionError("Expected " + expected.getSimpleName());
    }

    private static long hash(byte[] bytes) {
        long h = 0xcbf29ce484222325L;
        for (byte b : bytes)
            h = (h ^ (b & 255)) * 1099511628211L;
        return h;
    }

    public static void main(String[] args) {
        reject(() -> new StaticData(0), IllegalArgumentException.class);
        try (StaticData small = new StaticData(17)) {
            long p = small.zeroed(10, 8);
            same(p & 7, 0);
            reject(() -> small.zeroed(1, 1), IllegalStateException.class);
        }

        StaticData data = new StaticData(1 << 20);
        long oldCell;
        try (data; StaticData scratch = new StaticData(4096)) {
            byte[] text = "AIR keeps this string alive\0".getBytes(StandardCharsets.US_ASCII);
            byte[] saved = text.clone();
            byte[] tail = {1, (byte) 0xfd, 0, (byte) 0xff, 0};
            long first = data.blob(text, 64), second = data.blob(tail, 4);
            Arrays.fill(text, (byte) 'X'); // incoming Java bytes were copied, not borrowed
            same(first & 63, 0);
            same(second & 3, 0);
            same(NativeMemory.load(first + saved.length - 1, 1), 0);
            same(NativeMemory.load(second + tail.length - 1, 1), 0);
            long namedCell = data.cell(first);
            long unrelated = scratch.cell(0xdeadbeefL);
            oldCell = namedCell;
            same(data.getCell(namedCell), first);
            reject(() -> scratch.getCell(namedCell), IllegalArgumentException.class);
            reject(() -> data.getCell(first), IllegalArgumentException.class);
            reject(() -> data.setCell(namedCell + 1, 0), IllegalArgumentException.class);
            reject(() -> data.zeroed(Long.MAX_VALUE, 8), IllegalArgumentException.class);
            reject(() -> data.zeroed(0, 8), IllegalArgumentException.class);
            reject(() -> data.blob(new byte[0], 8), IllegalArgumentException.class);
            for (int align : new int[] {-1, 0, 3, 128}) {
                reject(() -> data.zeroed(1, align), IllegalArgumentException.class);
            }
            for (int align = 1; align <= 64; align *= 2) {
                long page = data.zeroed(4097, align);
                same(page & (align - 1), 0);
                for (int i = 0; i < 4097; i++)
                    same(NativeMemory.load(page + i, 1), 0);
            }
            long record = data.zeroed(24, 16);
            long leftCanary = 0x1234fedc876589abL, rightCanary = 0x76549999cafebabeL;
            NativeMemory.store(record, leftCanary, 8);
            NativeMemory.store(record + 16, rightCanary, 8);
            long old = 0xdeadbeefL;
            for (int i = 0; i < 2048; i++) {
                long chosen = (i & 1) == 0 ? first : second;
                byte[] want = (i & 1) == 0 ? saved : tail;
                same(TouchData.apply(unrelated, i), old);
                old = i;
                same(InstallBlob.apply(record + 8, chosen), chosen);
                same(NativeMemory.load(record, 8), leftCanary);
                same(NativeMemory.load(record + 16, 8), rightCanary);
                same(HashBlob.apply(record + 8, want.length), hash(want));
                same(HashBlob.apply(namedCell, saved.length), hash(saved));
            }
            data.setCell(namedCell, second);
            same(HashBlob.apply(namedCell, tail.length), hash(tail));
        }

        // Raw former addresses must never be dereferenced after close. The
        // managed owner rejects every access or new allocation instead.
        reject(() -> data.getCell(oldCell), IllegalStateException.class);
        reject(() -> data.setCell(oldCell, 0), IllegalStateException.class);
        reject(() -> data.blob(new byte[1], 1), IllegalStateException.class);
        reject(() -> data.zeroed(8, 8), IllegalStateException.class);
        reject(() -> data.cell(0), IllegalStateException.class);
        data.close();
        System.out.println("JVM static storage: " + checks + " blob, cell and lifetime checks");
    }
}
