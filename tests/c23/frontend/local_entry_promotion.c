#include <setjmp.h>

int promoted_select(int a, int b, int choose) {
    if (choose) return a + b;
    return a - b;
}

static volatile int observed;
static __attribute__((noinline)) void record(int value) { observed = value; }

int across_call(signed char a, unsigned short b, int choose) {
    if (choose) record(a);
    else record(b);
    return a - b;
}

int partial(unsigned n) {
    unsigned local = n;
    ((unsigned char *)&local)[0] = 0x54;
    return local == ((n & ~255u) | 0x54);
}

int opaque(int a, int choose) {
    int local = a;
    if (choose) __asm__ volatile ("incl %0" : "+m"(local) : : "cc");
    return local;
}

int qualified(int a, int choose) {
    volatile int v = a;
    _Atomic int w = a;
    if (choose) {
        v = 2;
        w = 3;
    }
    return v + w;
}

int merged(int a, int b, int mode) {
    int local;
    if (mode == 0) local = a;
    else if (mode == 1) local = b;
    else return 9;
    return local;
}

int resumed(int a) {
    jmp_buf jump;
    volatile int local = a;
    if (!setjmp(jump)) {
        local += 7;
        longjmp(jump, 1);
    }
    return local + a;
}

int main(void) {
    if (promoted_select(-20, 7, 0) != -27 || promoted_select(-20, 7, 1) != -13) return 1;
    if (across_call(-7, 65535, 1) != -65542 || observed != -7) return 2;
    if (across_call(-7, 65535, 0) != -65542 || observed != 65535) return 3;
    if (!partial(0x1345u) || opaque(-5, 1) != -4 || opaque(-5, 0) != -5) return 4;
    if (qualified(4, 0) != 8 || qualified(4, 1) != 5) return 5;
    if (merged(4, 7, 0) != 4 || merged(4, 7, 1) != 7 || merged(4, 7, 2) != 9) return 6;
    if (resumed(4) != 15) return 7;
    return 0;
}
