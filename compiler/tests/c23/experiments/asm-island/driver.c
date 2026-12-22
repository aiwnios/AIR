/* An isolated bridge model, including a deliberately wrong but safe control. */
extern void native_bridge(unsigned *, unsigned *, unsigned);
extern void native_no_bridge(unsigned *, unsigned *, unsigned);
extern const unsigned native_span;
/* The equivalent documented form is supported without a raw bridge. */
static void declared_edge(unsigned *dst,unsigned input) {
    unsigned result;
    __asm__ goto("leal 27(%1),%0; jmp %l[done]"
                 : "=a"(result) : "r"(input) : : done);
    return;
done:
    __asm__ volatile("movl %1,%0" : "=m"(*dst) : "r"(result));
}
int main(void) {
    if (native_span != EXPECTED_SPAN) return 1;
    for(unsigned i=0;i<257;i++){
        unsigned x=0, poison=1;
        native_bridge(&x,&poison,2*i);
        if(x != 2*i+27 || poison != 1) return 2;
        x=0;poison=1;
        native_no_bridge(&x,&poison,2*i);
        if(x != 0 || poison != 2*i+27) return 3;
        declared_edge(&x,2*i);
        if(x != 2*i+27) return 4;
    }
    return 0;
}
