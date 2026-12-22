/* A disabled layout has no backing object. Its unreachable address materialization
   must not create an object relocation, even when written as extended asm. */
extern int missing_layout;
int live_layout=43;
static inline __attribute__((always_inline)) int *relative(int *p) {
    asm("leaq %c1(%%rip), %0" : "=r"(p) : "i"(p));
    return p;
}
int *layout(void) {
    if (!0) return relative(&live_layout);
    return relative(&missing_layout);
}
/* Keep reachable condition-code dependencies intact; copies in a disabled
   branch, unlike side-section metadata, cannot make its call reachable. */
static inline __attribute__((always_inline)) unsigned long index_mask(unsigned long i,unsigned long n) {
    unsigned long mask;
    asm volatile("cmp %1,%2; sbb %0,%0" : "=r"(mask) : "r"(n),"r"(i) : "cc");
    return mask;
}
extern unsigned long disabled_lookup(unsigned long);
unsigned long lookup(unsigned long i,unsigned long n) {
    if (0) return disabled_lookup(i & index_mask(i,n));
    return index_mask(i,n);
}
int main(void) { return *layout()!=43 || lookup(3,4)!=~0UL || lookup(4,4)!=0; }
