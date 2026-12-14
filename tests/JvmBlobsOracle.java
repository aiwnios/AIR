import air.runtime.ModuleBlobs;
import air.runtime.NativeMemory;
import java.util.Arrays;
import java.nio.file.Files;
import java.nio.file.Path;

public final class JvmBlobsOracle {
    static void same(long x, long y) {
        if (x != y)
            throw new AssertionError(x + " != " + y);
    }

    private static final class Isolated extends ClassLoader {
        Class<?> guest(byte[] bytes) {
            return defineClass("ModuleData", bytes, 0, bytes.length);
        }
    }

    public static void main(String[] args) throws Exception {
        byte[] image = Files.readAllBytes(Path.of("ModuleData.class"));
        Class<?> a = new Isolated().guest(image);
        Class<?> b = new Isolated().guest(image);
        long head = (long) a.getMethod("base").invoke(null);
        long independent = (long) a.getMethod("distinct").invoke(null);
        long otherClass = (long) b.getMethod("base").invoke(null);
        if (head == independent || head == otherClass || independent == otherClass)
            throw new AssertionError("Raw blobs alias across symbol IDs or class loaders");
        same(head & 63, 0);
        same(independent & 31, 0);
        same((long) a.getMethod("offset").invoke(null), head + 3);
        byte[] want = {0, (byte) 0x80, 0, (byte) 0xff, 1, 127};
        for (int i = 0; i < want.length; ++i)
            same(NativeMemory.load(head + i, 1), want[i] & 255);
        long big = (long) a.getMethod("large").invoke(null);
        for (int i = 0; i < 32767; ++i)
            same(NativeMemory.load(big + i, 1), i * 11 & 255);
        NativeMemory.store(head, 97, 1);
        same((long) a.getMethod("base").invoke(null), head);
        same(NativeMemory.load(head, 1), 97);
        same(NativeMemory.load(independent, 1), 0);
        same(NativeMemory.load(otherClass, 1), 0);
        if (!Arrays.equals(ModuleBlobs.readCString(a, head), new byte[] {97, (byte) 0x80, 0}))
            throw new AssertionError("Wrong bounded interior CString");
        if (!Arrays.equals(ModuleBlobs.readCString(a, head + 1), new byte[] {(byte) 0x80, 0}))
            throw new AssertionError("Wrong suffix CString");
        if (ModuleBlobs.readCString(b, head) != null)
            throw new AssertionError("A different Class does not own this region");
        try {
            ModuleBlobs.readCString(a, head + 3);
            throw new AssertionError("Unterminated source accepted");
        } catch (IllegalArgumentException expected) {
        }
        java.lang.ref.Reference.reachabilityFence(a);
        java.lang.ref.Reference.reachabilityFence(b);
        System.out.println("JVM module blobs: 32,773 exact bytes and isolated loader storage verified");
    }
}
