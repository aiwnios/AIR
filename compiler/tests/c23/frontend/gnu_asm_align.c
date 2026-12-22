/* Check instruction placement, not just that the assembler accepts .align.
   Local labels and real C branches span multiple different measured sites. */
long air_align_data = 41;

static __attribute__((noinline,section(".air_asm_align")))
long sample(unsigned long n, int arm) {
    unsigned long a, b, c, d, before, after;
    __asm__ volatile(
        "test %0,%0; jz 3f; jmp 1f; .align 16\n"
        "1: jmp 2f; .p2align 6\n"
        "2: dec %0; jnz 2b\n"
        "3: leaq 1b(%%rip),%1; leaq 2b(%%rip),%2"
        : "+a"(n), "=r"(a), "=r"(b) : : "cc");
    if (n || (a & 15) || (b & 63)) return -1;
    if (arm) {
        __asm__ volatile(
            ".balign 32; nop; 4: .p2align 5,0x90,1\n"
            "5: leaq 4b(%%rip),%0; leaq 5b(%%rip),%1"
            : "=r"(c), "=r"(d));
        if ((c & 31) != 1 || c != d) return -2;
    } else {
        __asm__ volatile(
            ".balign 16; .skip 15,0x90; 6: .p2align 4,,1\n"
            "7: leaq 6b(%%rip),%0; leaq 7b(%%rip),%1"
            : "=r"(before), "=r"(after));
        if ((after & 15) || before+1 != after) return -3;
    }
    long *p;
    __asm__ volatile("nop; .p2align %c2; leaq %c1(%%rip),%0"
        : "=r"(p) : "i"(&air_align_data), "i"(5));
    return *p + arm;
}
int main(void) {
    return sample(0,0) != 41 || sample(0,1) != 42 ||
           sample(11,0) != 41 || sample(11,1) != 42;
}
