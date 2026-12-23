/* A "memory" clobber keeps the raw asm a memory barrier and a "cc" clobber
 * is accepted. The C23 frontend records both on AirRawAsm even though the
 * legacy opaque contract already treats the asm as a full barrier; this
 * fixture pins the observable behaviour across that future contract switch. */
#include <stdio.h>

int main(void) {
    int x = 1;
    int *p = &x;
    __asm__ volatile("movl $42, (%0)" : : "r"(p) : "memory");
    printf("mem %d\n", x);

    int y = 7;
    int *q = &y;
    __asm__ volatile("addl $1, (%0)" : : "r"(q) : "memory");
    printf("rmw %d\n", y);

    __asm__ volatile("" ::: "memory");

    int z = 3;
    __asm__ volatile("addl $1, %0" : "+r"(z) : : "cc");
    printf("cc %d\n", z);

    /* memory clobber with a memory operand in the same statement */
    int w = 5;
    __asm__ volatile("addl $2, %0" : "+m"(w) : : "memory");
    printf("mm %d\n", w);
    return 0;
}
