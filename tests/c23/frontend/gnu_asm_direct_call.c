/* Call a genuine out-of-line SysV routine from source-authored inline asm.
   Its entry verifies the stack and deliberately overwrites caller-save
   registers. No C declaration or codegen is needed for the called symbols. */
__asm__(
    ".text\n"
    ".globl air_call_probe\n"
    ".globl air_call_probe_alt\n"
    "air_call_probe:\n"
    "air_call_probe_alt:\n"
    "mov %rsp,%rcx; and $15,%ecx; cmp $8,%ecx; jne 1f\n"
    "imul $19,%rdi,%rax\n"
    "xor %edi,%edi; xor %ecx,%ecx; xor %edx,%edx\n"
    "xor %r8d,%r8d; xor %r9d,%r9d\n"
    "ret\n"
    "1: mov $-1,%rax; ret\n"
);

#if USE_ALTERNATE_ASM_TARGET
#define TARGET "air_call_probe_alt"
#else
#define TARGET "air_call_probe"
#endif

static __attribute__((noinline,section(".air_asm_calls")))
unsigned long run(unsigned long input,unsigned long x,unsigned n) {
    /* A genuine dynamic frame also checks the ABI when alloca is present.
       Keep original C integer state live across the opaque assembly. */
    volatile unsigned char mem[n];
    mem[n-1]=(unsigned char)input;
    unsigned long arg=input, result, keep=x*11+5;
    __asm__ volatile("call " TARGET "@PLT"
                     : "=a"(result), "+D"(arg)
                     : : "rcx", "rdx", "r8", "r9", "cc", "memory");
    return result+keep+mem[n-1]+arg+input;
}

int main(void) {
    unsigned long value=17;
    for (unsigned n=3;n<100;++n) {
        value = value * 9 + 0xc011ab1e;
        unsigned long reference = value*20+n*11+5+(unsigned char)value;
        if (run(value,n,n) != reference) return 1;
    }
    return 0;
}
