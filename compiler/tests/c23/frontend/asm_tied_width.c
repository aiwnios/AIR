unsigned long seen;
__asm__(".text\n"
        "air_wide_tie:\n"
        "movq %rax, seen(%rip)\n"
        "movl $0x87654321, %eax\n"
        "ret\n");
static unsigned probe(unsigned long input) {
    unsigned out;
    __asm__ volatile ("call air_wide_tie" : "=a"(out) : "0"(input) : "memory");
    return out;
}
static long probe_signed(long input) {
    int out;
    __asm__ volatile ("call air_wide_tie" : "=a"(out) : "0"(input) : "memory");
    return out;
}
/* Clang rejects a narrower input matched to a wider output. GNU C
   accepts this direction, with the written bits set by the template. */
#ifndef __clang__
static unsigned long probe_inverse(unsigned input) {
    unsigned long out;
    __asm__ volatile ("movl %k1, %k0" : "=a"(out) : "0"(input));
    return out;
}
#endif
int main(void) {
    const unsigned long token=0x9abcdef012345678UL;
    return probe(token)!=0x87654321U || seen!=token ||
#ifndef __clang__
           probe_inverse(0x87654321U)!=0x87654321UL ||
#endif
           probe_signed(-0x123456788765432L)!=-2023406815L ||
           seen!=(unsigned long)-0x123456788765432L;
}
