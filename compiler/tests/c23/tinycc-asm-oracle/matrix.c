/* Focused x86-64 GNU assembler semantics from TinyCC's asm tests.
 * Build each case separately so rejection of one does not mask others. */
#include <stdio.h>
#ifndef CASE
#error CASE must select one fixture
#endif

#if CASE == 1
/* Extended asm references a future fragment; another basic asm takes
 * the addresses, puts the distance in EAX, and a final fragment saves it. */
static void probe(void) {
    unsigned embedded, actual;
    asm volatile("1: movl $2f-1b,%%eax; movl %%eax,%0" : "=m"(embedded));
    asm volatile("2: lea 2b(%rip),%eax; lea 1b(%rip),%ecx; subl %ecx,%eax");
    asm volatile("movl %%eax,%0" : "=m"(actual));
    printf("numeric %u\n", embedded-actual);
}
#elif CASE == 2
static void probe(void) {
    unsigned result;
    /* First use sees original X; later use sees X=Y. The ordinary label
     * spells a separate symbol at the first location. */
    asm volatile(".data; oracle_label:; .set oracle_X,.; .long 789;"
                 "oracle_Y:; .long 999; .previous");
    asm volatile("movl oracle_X(%%rip), %%eax; addl oracle_label(%%rip),%%eax;"
                 "movl %%eax,%0; .set oracle_X,oracle_Y" : "=m"(result));
    printf("section %u\n", result);
    asm volatile("movl oracle_X(%%rip),%%eax; movl %%eax,%0" : "=m"(result));
    printf("alias %u\n", result);
}
#elif CASE == 3
static void probe(void) {
    unsigned result;
    asm volatile(".text; leal oracle_here(%rip),%eax; leal .(%rip),%ecx;"
                 "subl %ecx,%eax; .set oracle_here,.; jmp oracle_save");
    asm volatile(".text; .set oracle_save,.; movl %%eax,%0" : "=m"(result));
    printf("dot %u\n", result);
}
#elif CASE == 4
static void probe(void) {
    unsigned value=41;
    asm volatile("incl %0" : "+m"(value));
    printf("local %u\n",value);
}
#elif CASE == 5
static void probe(void) {
    volatile unsigned n=9;
    unsigned items[n];
    asm volatile("movl $42,%0" : "=m"(items[0]));
    printf("vla %u\n",items[0]);
}
#elif CASE == 6
static void probe(void) {
    unsigned value;
    asm volatile("movl $0xabcdef,%eax");
    asm volatile("movl %%eax,%0" : "=m"(value));
    printf("raw %x\n",value);
}
#elif CASE == 7
/* Deliberately unsafe: GCC accepting text is not proof of safe ownership
 * of the compiler stack; the harness never links or executes this. */
void raw_stack_vla(unsigned count) {
    volatile unsigned a[count];
    a[0]=0;
    asm volatile("pushq %rax; movl $42,0(%rsp); popq %rax");
    asm volatile("" : : "m"(a[0]));
}
#elif CASE == 8
/* Hidden edges cross switch cases into a shared compiler-managed stack
 * output; gcc -O0 leaves this simple layout intact, as tcctest relies on. */
static void probe(void) {
    for (unsigned n=1;n<4;++n) {
        unsigned result=0;
        switch (n) {
        case 1:
            asm volatile(".text; movl $11,%eax; jmp oracle_dispatch");
            break;
        case 2:
            asm volatile(".text; movl $22,%eax; jmp oracle_dispatch");
            break;
        default:
            asm volatile(".text; movl $33,%eax");
            asm volatile(".set oracle_dispatch,.; movl %%eax,%0" : "=m"(result));
            break;
        }
        printf("edge %u\n",result);
    }
}
#else
#error unknown fixture
#endif

#if CASE != 7
int main(void) {
    probe();
    return 0;
}
#endif
