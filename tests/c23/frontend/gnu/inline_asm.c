int add9(int x) {
    __asm__ volatile ("addl $%c[k],%[x]" : [x] "+r"(x) : [k] "i"(9) : "cc");
    return x;
}
int main(void) {
    int a=5, b;
    asm volatile ("movl %1,%0" : "=r"(b) : "m"(a) : "memory");
    asm volatile ("" ::: "memory");
    asm volatile ("nop");
    return b+a!=10;
}
