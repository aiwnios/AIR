/* Legacy high-byte operands: every register named by the instruction has to
 * be encodable without a REX prefix, so AIR must keep companions in a/b/c/d.
 * GCC -O0 (the oracle) has the same requirement; GCC's own -O2 allocation is
 * known to be unreliable for %h, so the reference is built at -O0 only. */
#include <stdio.h>

int main(void) {
    unsigned x = 0x1234, lo = 0;
    __asm__ volatile("movb %h1, %b0" : "+q"(lo) : "r"(x));
    printf("reg %#x\n", lo);

    int a = 0;
    int *p = &a;
    __asm__ volatile("movb %h1, %0" : "=m"(*p) : "r"(x));
    printf("mem %#x\n", a & 0xff);

    unsigned hi = 0x1100, y = 0x2234;
    __asm__ volatile("xchgb %h0, %b1" : "+Q"(hi), "+r"(y));
    printf("xchg %#x %#x\n", hi, y);

    unsigned o1 = 0x1100, o2 = 0x2234, o3 = 0x3300, o4 = 0x4456;
    __asm__ volatile("xchgb %h0, %b1\n\txchgb %h2, %b3"
                     : "+Q"(o1), "+r"(o2), "+Q"(o3), "+r"(o4));
    printf("four %#x %#x %#x %#x\n", o1, o2, o3, o4);

    unsigned z = 0, tied = 0xabcd1234;
    __asm__ volatile("xchgb %b0, %h0" : "=Q"(z) : "0"(tied));
    printf("tied %#x\n", z);
    return 0;
}
