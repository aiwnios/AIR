_BitInt(37) narrow(_BitInt(37) x) {
    _BitInt(37) y;
    asm("movq %1,%0" : "=r"(y) : "g"(x));
    return y;
}
unsigned _BitInt(125) transform(unsigned _BitInt(125) x,unsigned *calls) {
    unsigned _BitInt(125) y;
    /* GCC may print a register pair for g, so inspect it only in a comment.
       This still forces evaluation and tests the AIR wide-rvalue spill. */
    asm volatile("# %0" : : "g"((++*calls,x+3)));
    unsigned _BitInt(125) source=x+3;
    asm("leaq %1,%%rax; leaq %0,%%rcx; movq (%%rax),%%rdx; movq %%rdx,(%%rcx); movq 8(%%rax),%%rdx; movq %%rdx,8(%%rcx)"
        : "=m"(y) : "m"(source) : "rax","rcx","rdx");
    return y;
}
