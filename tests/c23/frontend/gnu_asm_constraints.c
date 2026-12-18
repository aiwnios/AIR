static unsigned high_byte(unsigned x) {
    unsigned y;
    __asm__ volatile("xchgb %b0,%h0" : "=Q"(y) : "0"(x));
    return y;
}

#if !defined(__clang__)
/* GCC accepts q with %h when allocation selects an encodable legacy pair. */
static unsigned high_byte_auto(unsigned x) {
    unsigned y;
    __asm__ volatile("xchgb %b0,%h0" : "=q"(y) : "0"(x));
    return y;
}
static int address_modifiers(int x) {
    unsigned long ptr;
    unsigned long other;
    __asm__ volatile("mov %P1,%0" : "=r"(ptr) : "p"(&x));
    __asm__ volatile("lea %a1,%0" : "=r"(other) : "p"(&x));
    return ptr == (unsigned long)&x && ptr == other;
}
#endif

static unsigned long multiply(unsigned x,unsigned y) {
    unsigned lo,hi;
    __asm__ volatile("mull %3" : "=a"(lo),"=d"(hi) : "a"(x),"r"(y) : "cc");
    return ((unsigned long)hi<<32)|lo;
}

static unsigned immediate_or_reg(unsigned x,unsigned shift) {
    __asm__ volatile("btsl %1,%0" : "+m"(x) : "Ir"(shift) : "cc");
    return x;
}

static int checked_immediates(void) {
    int sum;
    __asm__ volatile("movl %1,%0; addl %2,%0; addl %3,%0; addl %4,%0; addl %5,%0; addl %6,%0"
                     : "=&r"(sum) : "I"(31), "J"(63), "K"(-128), "L"(255), "M"(3), "N"(255) : "cc");
    return sum;
}

int main(void) {
    if (high_byte(0xabcd1234) != 0xabcd3412) return 1;
#if !defined(__clang__)
    if (high_byte_auto(0x12345678) != 0x12347856 || !address_modifiers(8)) return 2;
#endif
    if (checked_immediates() != 479) return 3;
    if (immediate_or_reg(0,31) != 0x80000000U || immediate_or_reg(2,3) != 10) return 4;
    for (unsigned x=0xffffff00U; x!=0; ++x) {
        unsigned y=x ^ 0xf0f0f0U;
        if (multiply(x,y) != (unsigned long)x*y) return 5;
    }
    return 0;
}
