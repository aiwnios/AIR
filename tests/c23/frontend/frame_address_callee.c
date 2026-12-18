#if !__has_builtin(__builtin_frame_address)
#error frame address builtin undiscoverable
#endif

__attribute__((noinline)) void *own_frame(void) {
    return __builtin_frame_address(0);
}

__attribute__((noinline)) int verify_frame(unsigned depth, void *expected) {
    void *frame;
    switch (depth) {
    case 0:
        __asm__ volatile("movq %%rbp, %0" : "=r"(expected));
        frame=__builtin_frame_address(0);
        break;
    case 1: frame=__builtin_frame_address(1); break;
    case 2: frame=__builtin_frame_address(2); break;
    case 3: frame=__builtin_frame_address(3); break;
    default: return 0;
    }
    return frame == expected;
}

#if !__has_builtin(__builtin_return_address)
#error return address builtin undiscoverable
#endif
__attribute__((noinline)) void *saved_return(unsigned depth) {
    return depth ? __builtin_return_address(1) : __builtin_return_address(0);
}
