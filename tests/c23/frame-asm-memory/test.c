static unsigned choose(int n) {
    unsigned v=0xdeadbeef, w=0x76543210;
    if(n==3) {
        asm volatile (
            "movl $0x1234, %%eax; jmp 1f; movl $0x6666, %%eax; 1: movl %%eax,%0; movl $0x99a, %1"
            : "=m"(v), "=m"(w) : : "eax");
    }
    return v ^ w;
}
static unsigned large(void) {
    unsigned other;
    volatile char padding[1500];
    padding[1499]=71;
    asm volatile ("movl $0xabcd, %0" : "=m"(other));
    return other+padding[1499];
}
int main(void) {
    return choose(3)!=(0x1234^0x99a)||choose(4)!=(0xdeadbeef^0x76543210)||large()!=(0xabcd+71);
}
