/* QEMU correctness workload for the complete zlib adler32.c translation unit. */
#include "zlib.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    static unsigned char buf[131072];
    unsigned a = 1, b = 0;
    for (unsigned i = 0; i < sizeof buf; ++i) {
        buf[i] = (unsigned char)(i * 73u + (i >> 7));
        a = (a + buf[i]) % 65521;
        b = (b + a) % 65521;
        if (i < 256 || i % 5552 < 3 || i == sizeof buf - 1)
            assert(adler32_z(1, buf, i+1) == ((b << 16) | a));
    }
    printf("%08x\n", (b << 16) | a);
}
