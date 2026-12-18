/* A push of a label uses an absolute sign-extended imm32 relocation,
   unlike a RIP-relative LEA.  Compare both spellings at final link time.
   Keep the test unprivileged: Linux's IRET-to-self uses the same push. */
__attribute__((noinline,section(".text.air_local_push")))
static int local_addresses(void) {
    unsigned long first, second, forward, backward;
    asm volatile (".p2align 3\n\t"
                  "pushq $1f\n\tpopq %0\n\tleaq 1f(%%rip), %2\n\t"
                  "1: nop\n\t"
                  "pushq $1b\n\tpopq %1\n\tleaq 1b(%%rip), %3"
                  : "=&r"(first), "=&r"(second), "=&r"(forward), "=&r"(backward)
                  : : "memory");
    return first == second && first == forward && second == backward;
}
int main(void) { return !local_addresses(); }
