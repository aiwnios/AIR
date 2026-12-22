#include <stdint.h>

static volatile int width = 8195;

[[gnu::noinline]] int check(int a, int b, int c, int d, int e, int f,
                                    int g, int h, int i, volatile unsigned char *p,
                                    int n) {
    return a+b+c+d+e+f+g+h+i == 45 && p[0] == 3 && p[n-1] == 9;
}

int main(void) {
    int n = width;
    volatile unsigned char outer[n];
    outer[0] = 77;
    /* >16 MiB cumulatively but just two arrays live. The call needs five
       outgoing stack arguments; none of them may clobber either VLA. */
    for (int j = 0; j < 2048; ++j) {
        alignas(256) volatile unsigned char inner[n];
        if (((uintptr_t)inner & 255) != 0) return 1;
        inner[0] = 3;
        inner[n-1] = 9;
        if (!check(1,2,3,4,5,6,7,8,9,inner,n) || inner[0] != 3) return 2;
    }
    return outer[0] != 77;
}
