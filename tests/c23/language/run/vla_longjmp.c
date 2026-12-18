#include <setjmp.h>
static jmp_buf target;
static volatile int width = 4099;

[[gnu::noinline]] void leave(void) {
    volatile char discarded[width];
    discarded[width-1] = 6;
    longjmp(target, discarded[width-1]);
}
int main(void) {
    volatile char kept[width];
    kept[0] = 3;
    /* A conforming setjmp invocation must be a complete controlling
       expression, or compared with an integer constant in such an expression. */
    if (setjmp(target) == 0) leave();
    return kept[0] != 3;
}
