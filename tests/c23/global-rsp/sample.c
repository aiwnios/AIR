#include "register.h"

int stack_samples(unsigned int count) {
    unsigned long physical;
    asm volatile("movq %%rsp,%0" : "=r"(physical), ASM_CALL_CONSTRAINT : : "memory");
    unsigned long before=current_stack_pointer;
    if(physical!=before) return 1;
    {
        volatile unsigned char a[count];
        a[0]=17;
        a[count-1]=93;
        asm volatile("movq %%rsp,%0" : "=r"(physical), ASM_CALL_CONSTRAINT : : "memory");
        unsigned long inner=current_stack_pointer;
        if(inner!=physical || inner>=before || (unsigned long)&a[0]<inner ||
           (unsigned long)&a[count-1]>=before || a[0]!=17 || a[count-1]!=93)
            return 2;
    }
    asm volatile("" : ASM_CALL_CONSTRAINT : : "memory");
    if(current_stack_pointer!=before) return 3;
    return 0;
}

int stack_across_asm_call(unsigned int capacity) {
    volatile unsigned char frame[capacity];
    frame[0]=17;
    unsigned long call_alignment;
    /* The callee is inside the GNU-as fragment. This demonstrates the
       actual live physical register and call-time stack alignment without
       needing externally relocatable text in an operand. */
    asm volatile("call 1f\n jmp 2f\n"
                 "1: movq %1,%0\n andq $15,%0\n ret\n"
                 "2:"
                 : "=&r"(call_alignment),ASM_CALL_CONSTRAINT
                 : : "memory","cc");
    return call_alignment!=8 || frame[0]!=17;
}
