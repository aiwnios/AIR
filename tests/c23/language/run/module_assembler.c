/* All C function bodies use AIR; the tiny external symbols below are
 * explicitly declared as code/data in the input, not a C backend fallback. */
extern int from_asm(int);
extern const int asm_value;
__asm__(".pushsection .rodata\n"
        ".globl asm_value\n"
        "asm_value: .long 15\n"
        ".popsection");
int c_storage=6;
__asm__(".text\n.globl from_asm\n.type from_asm,@function\n"
        "from_asm:\n leal 2(%rdi), %eax\n ret\n"
        ".size from_asm, .-from_asm");
int main(void) { return from_asm(c_storage) + asm_value != 23; }
