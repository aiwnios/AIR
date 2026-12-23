/* Scalar float/double operands with the SSE "x" constraint. The value has to
 * reach an XMM register (and come back for outputs) exactly like GCC. */
#include <stdio.h>

int main(void) {
    float a = 1.5f, b = 0;
    __asm__ volatile("movaps %1, %0" : "=x"(b) : "x"(a));
    printf("f-in-out %g\n", b);

    double d = 2.25, e = 0;
    __asm__ volatile("movapd %1, %0" : "=x"(e) : "x"(d));
    printf("d-in-out %g\n", e);

    float c = 3.5f;
    __asm__ volatile("addss %1, %0" : "+x"(c) : "x"(a));
    printf("f-plus %g\n", c);

    /* Non-addressable rvalue input: the value is staged through a GPR. */
    float f = 4.5f, g = 0;
    __asm__ volatile("movaps %1, %0" : "=x"(g) : "x"(f + 1.0f));
    printf("f-rvalue %g\n", g);

    double h = 1.25, i = 0;
    __asm__ volatile("movapd %1, %0" : "=x"(i) : "x"(h));
    printf("d-second %g\n", i);

    /* Explicit %x modifier and the default spelling name the same register. */
    float j = 7.5f, k = 0;
    __asm__ volatile("movaps %x1, %x0" : "=x"(k) : "x"(j));
    printf("f-explicit %g\n", k);
    return 0;
}
