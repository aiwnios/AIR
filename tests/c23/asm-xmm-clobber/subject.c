/* XMM and x87 clobber names are part of GCC's x86 asm syntax. The C23 raw
 * asm path already treats every XMM register as destroyed, so these names
 * must be accepted rather than rejected as unsupported GPR clobbers. */
#include <stdio.h>

int main(void) {
    int x = 5;
    __asm__ volatile("addl $1, %0" : "+r"(x)
                     : : "xmm0", "xmm15", "st", "st(3)", "fpsr");
    printf("gpr %d\n", x);

    typedef int v4 __attribute__((vector_size(16)));
    v4 a = {1, 2, 3, 4}, b = {0, 0, 0, 0};
    __asm__ volatile("movdqu %1, %0" : "=x"(b) : "x"(a) : "xmm0", "st(1)");
    printf("xmm %d %d\n", b[0], b[3]);
    return 0;
}
