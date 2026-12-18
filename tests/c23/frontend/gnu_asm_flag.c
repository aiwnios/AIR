/* Observe multiple outputs from the same flags, with a normal register
   output and a computed C destination. Check the entire object width. */
#if !__GCC_ASM_FLAG_OUTPUTS__
# error no x86 flags output feature macro
#endif
static int compare(unsigned long x) {
    unsigned i=0;
    unsigned long carry[2]={~0UL,33};
    long negative=99;
    short nooverflow=3;
    int more=7;
    _Bool zero=1;
    unsigned char parity=9,positive=9;
    __asm__ volatile(
        "addq $1,%[sum]; .p2align 4,,1"
        : "=@ccnae"(carry[i++]), "=@ccs"(negative), "=@ccno"(nooverflow),
          "=@ccnbe"(more), "=@ccz"(zero), "=@ccp"(parity), "=@ccns"(positive),
          [sum] "+r"(x) : : "cc");
    return x!=0 || carry[0]!=1 || carry[1]!=33 || i!=1 || negative!=0 ||
           nooverflow!=1 || more!=0 || zero!=1 || parity!=1 || positive!=1;
}
static int selection(int v){
    int z=-1;
    __asm__ goto("testl %[arg],%[arg]; jnz %l[nonzero]"
        : "=@cce"(z) : [arg] "r"(v) : : nonzero);
    return z==1?19:-1;
nonzero:
    return z==0?23:-1;
}
static int fixed_pair(unsigned n) {
    int zero=7, carry=-1;
    __asm__ volatile("subl %3,%0"
        : "+a"(n), "=@cce"(zero), "=@ccc"(carry) : "c"(3u));
    return (n==0?1:0)!=zero || (n>9?1:0)!=carry;
}
int main(void) {
    return compare(~0UL)||selection(0)!=19||selection(17)!=23||
           fixed_pair(2)||fixed_pair(3)||fixed_pair(7);
}
