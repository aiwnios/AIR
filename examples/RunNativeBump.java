import air.runtime.NativeMemory;

class RunNativeBump {
    public static void main(String[] args) {
        long addr = NativeMemory.allocate(Long.BYTES);
        try {
            NativeMemory.store(addr, 41L, Long.BYTES);
            long result = NativeBump.bump(addr);
            if (result != 42 || NativeMemory.load(addr, Long.BYTES) != result) {
                throw new AssertionError("Expected 42 in the result and in native memory");
            }
            System.out.println(result);
        } finally {
            NativeMemory.free(addr);
        }
    }
}
