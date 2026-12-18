void *own_frame(void);
int verify_frame(unsigned depth, void *expected);

/* Each of these frames must exist. A volatile return value prevents the
   reference compiler turning the next call into a sibling tail call. */
__attribute__((noinline)) static int level_2(void *expected) {
    volatile int ok=verify_frame(3,expected);
    return ok;
}
__attribute__((noinline)) static int level_1(void *expected) {
    volatile int ok=verify_frame(2,expected);
    volatile int nested=level_2(expected);
    return ok && nested;
}
__attribute__((noinline)) static int check_chain(void) {
    void *expected=__builtin_frame_address(0);
    volatile int ok=verify_frame(1,expected);
    volatile int nested=level_1(expected);
    return ok && nested;
}
void *saved_return(unsigned);
__attribute__((noinline)) static int check_return(void) {
    /* Compare two views of the same continuation in properly framed calls.
       Never unwind into an arbitrary startup caller. */
    void *outer = __builtin_return_address(0);
    volatile int ok = saved_return(1) == outer;
    return ok;
}
int main(void) {
    return !check_return() || !own_frame() || !verify_frame(0,0) || !check_chain();
}
