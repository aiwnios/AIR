static unsigned global[] = {42, 93, 186};
static int answer(int x) { return 14+x; }

typedef int (*fn_t)(int);

static __attribute__((noinline)) int exercise(unsigned n) {
    unsigned matrix[2][n];
    unsigned index=0, stored=0, initial;
    unsigned *row, *global_pointer;
    const char *literal;
    fn_t function_pointer;
    matrix[0][0]=17;

    /* Array lvalue with a side effect in its address, one decay and one
       index evaluation. Also check the read/write path uses the pointer. */
    __asm__ volatile("mov %1,%0" : "=r"(row) : "r"(matrix[index++]));
    __asm__ volatile("mov %1,%0" : "=r"(global_pointer) : "rm"(global));
    __asm__ volatile("mov %1,%0" : "=r"(literal) : "r"("native"));
    __asm__ volatile("" : "=r"(function_pointer) : "0"(answer));
    __asm__ volatile("movl %1,%0" : "=r"(initial) : "m"(global));
    __asm__ volatile("movl $103,%0" : "=m"(matrix[0]));
    __asm__ volatile("movl (%1),%0" : "=r"(stored) : "r"(matrix[0]));
    return index!=1||row!=matrix[0]||global_pointer!=global||
           literal[2]!='t'||function_pointer(28)!=42||initial!=42||
           stored!=103;
}

int main(void) {
    return exercise(2)||exercise(15);
}
