static __attribute__((noinline)) int branch(int path) {
    int output = 0;
    switch (path) {
    case 1:
        asm("movl $53, %eax; movl $10, %ecx; jmp local_destination");
        output = -100;
        break;
    case 2:
#if UNDEFINED_LIVE_IN
        asm("movl $89, %eax; jmp local_destination");
#else
        asm("movl $89, %eax; movl $23, %ecx; jmp local_destination");
#endif
        output = -200;
        break;
    case 0:
        asm("movl $141, %eax; movl $99, %ecx");
#if SET_ANCHOR
        asm(".set local_destination, .; subl %%ecx, %%eax; movl %%eax, %0" : "=m"(output));
#else
        asm("local_destination=.; subl %%ecx, %%eax; movl %%eax, %0" : "=m"(output));
#endif
        break;
    }
    return output;
}
static __attribute__((noinline)) int adjacent(void) {
    int output;
    asm("movl $677, %eax; movl $76, %ecx");
    asm("subl %%ecx, %%eax; movl %%eax, %0" : "=m"(output));
    return output;
}
int main(void) {
    for (int i=0;i<127;i++) {
        if(branch(0)!=42 || branch(1)!=43 || branch(2)!=66 || branch(3)!=0 || adjacent()!=601)
            return 1;
    }
    return 0;
}
