/* Model two source-authored non-C ABIs and prove the surrounding C function
   still preserves its caller's physical callee-save registers. */
__asm__(
    ".text\n"
    ".globl air_kernel_call_model\n"
    "air_kernel_call_model:\n"
    "movq %rax,(%rcx)\n"
    "xor %ecx,%ecx; xor %ebx,%ebx\n"
    "xor %r8d,%r8d; xor %r9d,%r9d; xor %r10d,%r10d; xor %r11d,%r11d\n"
    "ret\n"
    ".globl air_custom_pair_model\n"
    "air_custom_pair_model:\n"
    "add $7,%r12; imul $3,%r13,%r13\n"
    "xor %r8d,%r8d; xor %r9d,%r9d; xor %r10d,%r10d; xor %r11d,%r11d\n"
    "ret\n"
    ".globl air_callee_save_wrapper\n"
    "air_callee_save_wrapper:\n"
    "push %rbx; push %r12; push %r13\n"
    "mov $12831,%ebx; mov $34719,%r12d; mov $55735,%r13d\n"
    "call air_callee_save_body\n"
    "cmp $12831,%rbx; jne 1f; cmp $34719,%r12; jne 1f; cmp $55735,%r13; je 2f\n"
    "1: mov $-1,%rax\n"
    "2: pop %r13; pop %r12; pop %rbx; ret\n"
);

unsigned long air_callee_save_body(unsigned long x,unsigned long y,unsigned n) {
    volatile unsigned char frame[n]; /* output moves cannot alter RSP */
    frame[n-1]=(unsigned char)x;
    unsigned long written=0;
    unsigned long status;
    register unsigned long value __asm__("rax")=x;
    __asm__ volatile("call air_kernel_call_model"
                     : "=c"(status) : "0"(&written), "r"(value)
                     : "ebx", "r8", "r9", "r10", "r11", "cc", "memory");
    register unsigned long first __asm__("r12")=written;
    register unsigned long second __asm__("r13")=y;
    __asm__ volatile("call air_custom_pair_model"
                     : "+r"(first), "+r"(second) :
                     : "r8", "r9", "r10", "r11", "cc");
    return first+second+status+frame[n-1];
}

extern unsigned long air_callee_save_wrapper(unsigned long,unsigned long,unsigned);
int main(void) {
    unsigned long x=1,y=17;
    for(unsigned n=1;n<258;++n){
        x = x*7919+123;
        y = y*67-124;
        if(air_callee_save_wrapper(x,y,n)!=x+7+y*3+(unsigned char)x)return 1;
    }
    return 0;
}
