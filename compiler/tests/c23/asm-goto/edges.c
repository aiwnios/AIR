int no_output(int n) {
    asm goto("testl %0,%0; jne %l[negative]" : : "r"(n) : "cc" : negative);
    return 17;
negative:
    return 19;
}

int multi_output(int n,int value) {
    int written;
    /* +r counts twice: 2 explicit outputs + 1 input + 1 implicit input.
       %3 addresses that implicit input and aliases output %0. */
    asm goto ("movl $11,%1; cmpl $1,%[mode]; je %l4; "
              "addl $3,%3; cmpl $2,%[mode]; je %l[other]; addl $15,%1"
              : "+r"(value), "=&r"(written)
              : [mode] "r"(n)
              : "cc" : first,other);
    return value+written;
first:
    return 100+value+written;
other:
    return 200+value+written;
}

int fixed_output(int n) {
    int value;
    asm goto ("movq $123,%%rbx; movl $9,%0; testl %1,%1; jne %l[taken]; movl $11,%0"
              : "=&a"(value) : "r"(n) : "cc","rbx" : taken);
    return value+300;
taken:
    return value+400;
}
int tied_register(int n,int previous) {
    int value;
    asm goto("testl %2,%2; jne %l[hit]; addl $5,%0"
       : "=r"(value) : "0"(previous), "r"(n) : "cc" : hit);
    return value+500;
hit:
    return value+600;
}
int tied_memory(int n) {
    int pos=0,mem[2]={31,73};
    asm goto("jmp 1f\n .long (%l[hit]) - .\n1: addl $7,%0; testl %1,%1; jne %l[hit]"
        : "+m"(mem[pos++]) : "r"(n) : "cc","memory" : hit);
    return pos*1000+mem[0]+mem[1];
hit:
    return pos*2000+mem[0]+mem[1];
}

static volatile int nbytes=8195;
int backed_edge(void) {
    int i=0;
back:
    volatile unsigned char local[nbytes];
    local[nbytes-1]=7;
    int count=++i<384;
    asm goto("testl %0,%0; jne %l[back]" : : "r"(count) : "cc" : back);
    return i*10+local[nbytes-1];
}

int pinned_selector_fallback(int n) {
    asm goto("testl %0,%0; jnz %l[yes]"
       : : "r"(n) : "cc","r12","r13","r14","r15" : yes);
    return 391;
yes:
    return 392;
}

int shadowed_labels(int n) {
    int value=0;
    {
        __label__ same;
        asm goto("testl %0,%0; jnz %l[same]" : : "r"(n) : "cc" : same);
        value+=17;
same:
        value+=23;
    }
    {
        __label__ same;
        asm goto("testl %0,%0; jz %l[same]" : : "r"(n) : "cc" : same);
        value+=31;
same:
        value+=41;
    }
    return value;
}

int reversed_numeric_labels(int n) {
    // One input: %l1 is the first declared label, %l2 the second.
    // The branch order intentionally differs from the declaration order.
    asm goto("cmpl $1,%0; je %l2; cmpl $2,%0; je %l1"
             : : "r"(n) : "cc" : second,first);
    return 41;
first:
    return 43;
second:
    return 47;
}
