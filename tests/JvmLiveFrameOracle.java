import air.runtime.NativeMemory;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicLong;

/** Verify the bounded host view of the actual native backing of Java-emitted frames. */
public final class JvmLiveFrameOracle {
    private static void same(long actual,long expected) {
        if(actual!=expected) throw new AssertionError(actual+" != "+expected);
    }
    private static void denied(Runnable action) {
        try {
            action.run();
            throw new AssertionError("Unexpected frame access");
        } catch(IndexOutOfBoundsException | IllegalStateException expected) {}
    }
    public static void main(String[] args) throws Exception {
        long outer=NativeMemory.allocateFrame(16,3), base=((outer+15)&~15L)+3;
        try {
            same(NativeMemory.frameBytesRemaining(base),16);
            same(NativeMemory.frameBytesRemaining(base-1),-1);
            same(NativeMemory.frameBytesRemaining(base+16),-1);
            NativeMemory.writeFrame(base,new byte[]{65,73,82,0},4);
            if(!Arrays.equals(NativeMemory.readFrameCString(base,4),new byte[]{65,73,82}))
                throw new AssertionError("NUL copy mismatch");
            denied(()->NativeMemory.readFrame(base+15,2));
            denied(()->NativeMemory.writeFrame(base+15,new byte[2],2));
            long inner=NativeMemory.allocateFrame(8,0), innerBase=(inner+15)&~15L;
            try {
                same(NativeMemory.frameBytesRemaining(base+1),15);
                same(NativeMemory.frameBytesRemaining(innerBase),8);
                denied(()->NativeMemory.freeFrame(outer));
                AtomicLong other=new AtomicLong();
                Thread thread=new Thread(()->other.set(NativeMemory.frameBytesRemaining(innerBase)));
                thread.start(); thread.join();
                same(other.get(),-1);
            } finally { NativeMemory.freeFrame(inner); }
            same(NativeMemory.frameBytesRemaining(innerBase),-1);
        } finally { NativeMemory.freeFrame(outer); }
        same(NativeMemory.frameBytesRemaining(base),-1);
        System.out.println("AIR JVM: live frame bounds, nesting, thread scope and retirement passed");
    }
}
