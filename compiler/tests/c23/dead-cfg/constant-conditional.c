/* A compile-time portability choice should not allocate an inline result
 * slot. Keep value conversions, side effects, and opaque dead-arm labels. */
extern unsigned unavailable(unsigned);
volatile unsigned calls;
static __attribute__((noinline)) unsigned next(void) { return ++calls; }
unsigned selected(void) { return 1 ? next() : unavailable(unavailable(7)); }
static unsigned alternative(void) { return 0 ? unavailable(0) : next(); }
static unsigned choose(unsigned *p) { return (*p)++ ?: next(); }
static unsigned guarded(void) {
    return 1 ? 17u : ({
        asm(".pushsection .rodata.air_c23_arm,\"a\"\n"
            ".globl air_dead_arm_marker\n"
            "air_dead_arm_marker: .byte 41\n.popsection");
        0u;
    });
}
int main(void) {
    int x=4, *p=&x;
    const int *q=1 ? p : (const int *)0;
    const int *nil=0 ? p : 0;
    unsigned arg=11;
    if(selected()!=1 || alternative()!=2 || calls!=2)return 1;
    if((1 ? (signed char)-1 : (unsigned int)7)!=~0u)return 2;
    if(q!=&x||nil!=0||choose(&arg)!=11||arg!=12||calls!=2)return 3;
    arg=0;
    if(choose(&arg)!=3||arg!=1||calls!=3)return 4;
    int n=2;
    if((1 ? 3 : (int)sizeof(int[++n]))!=3||n!=2)return 5;
    return guarded()!=17;
}
