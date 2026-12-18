/* Numeric labels and scoped location snapshots share a function; their
   machine state is expressed through ordinary GNU asm operands. */
static __attribute__((noinline)) int test_refs(void) {
    unsigned offset;
    unsigned long begin,end;
    __asm__ volatile("7: movl $9f-7b,%%edx; movl %%edx,%0"
                     : "=m"(offset) : : "edx");
    __asm__ volatile("9: leaq 9b(%%rip),%0; leaq 7b(%%rip),%1"
                     : "=&r"(end), "=&r"(begin));
    return end>begin && end-begin==offset;
}

static __attribute__((noinline)) int test_snapshot(void) {
    int before,after,alias;
    __asm__ volatile(".data; Y=.; .int 27; .int 51; X=.-4; Q=X+0; .previous");
    __asm__ volatile(".text; movl X(%%rip),%0; X=Y" : "=&r"(before));
    __asm__ volatile("movl X(%%rip),%0; movl Q(%%rip),%1" : "=&r"(after),"=&r"(alias));
    return before==51 && after==27 && alias==51;
}

int main(void) {
    return !test_refs() || !test_snapshot();
}
