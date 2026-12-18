/* Four early outputs in distinct prescribed registers, four matching
   inputs, and an independent generic operand, as with x86 string ops. */
static unsigned long tied_pressure(unsigned long x,unsigned long n) {
    unsigned long s,d,a,c;
    __asm__ volatile(
        "addq $1, %[s]\n\t"
        "addq $2, %[d]\n\t"
        "addq $3, %[a]\n\t"
        "addq %[n], %[c]"
        : [s] "=&S"(s), [d] "=&D"(d), [a] "=&a"(a), [c] "=&c"(c)
        : "0"(x), "1"(x+7), "2"(x+11), "3"(x+13), [n] "g"(n)
        : "cc", "memory");
    return s + 2*d + 4*a + 8*c;
}

int main(void) {
    for (unsigned j=0; j<500; ++j)
        if(tied_pressure(j, j ^ 0xabcU) != 15UL*j + 1 + 18 + 56 + 104 + 8UL*(j ^ 0xabcU))
            return 1;
    return 0;
}
