__attribute__((noinline)) static void clobber_r12(void) {
    __asm__ volatile("movq $1, %%r12" ::: "r12");
}

__attribute__((noinline)) long bound_operand(long x) {
    register long local __asm__("r12") = x;
    __asm__ volatile("addq $5, %%r12" : "+r"(local) : : "cc");
    clobber_r12();

    long both;
    __asm__ volatile("leaq (%1,%2),%0" : "=r"(both) : "r"(local), "r"(local));

    register long tied __asm__("r14");
    __asm__ volatile("addq $3, %0" : "=r"(tied) : "0"(both) : "cc");

    register long out __asm__("r13");
    __asm__ volatile("movq %1, %%r13" : "=r"(out) : "r"(both));
    return out+tied;
}

/* Do not use another register variable to test preservation: its own
   operand setup would restore the value before observing a callee bug. */
__asm__(".text\n"
        ".globl fixed_binding_preserves_r12\n"
        ".type fixed_binding_preserves_r12,@function\n"
        "fixed_binding_preserves_r12:\n"
        "pushq %r12\n"
        "pushq %r13\n"
        "pushq %r14\n"
        "movq $0x12345678,%r12\n"
        "movq $0x23456789,%r13\n"
        "movq $0x3456789a,%r14\n"
        "call bound_operand\n"
        "cmpq $0x12345678,%r12\n"
        "jne 1f\n"
        "cmpq $0x23456789,%r13\n"
        "jne 1f\n"
        "cmpq $0x3456789a,%r14\n"
        "je 2f\n"
        "1: movq $-1,%rax\n"
        "2: popq %r14\n"
        "popq %r13\n"
        "popq %r12\n"
        "ret\n"
        ".size fixed_binding_preserves_r12,.-fixed_binding_preserves_r12");
long fixed_binding_preserves_r12(long x);

int main(void) {
    for (long x=-9; x<257; ++x)
        if (fixed_binding_preserves_r12(x) != 4*x+23) return 1;
    return 0;
}
