/* Keep the array member decay, pointer cast and &* used in Linux head64.c. */
extern struct table {
    int prefix;
    int entries[4];
} table;

static inline __attribute__((__always_inline__, __pure__))
void *runtime_address(void *p)
{
    asm("leaq %c1(%%rip), %0" : "=r"(p) : "i"(p));
    return p;
}

int *direct(void)
{
    return runtime_address(&table.entries[2]);
}

int *entry_alias(void)
{
    int *p = (void *)(unsigned long)table.entries;
    int padding = 0;
    return (int *)runtime_address(&*p) + padding;
}

static inline __attribute__((always_inline))
int add_immediate(int n, int r)
{
    asm("leal %c1(%2), %0" : "=r"(r) : "i"(n), "r"(r));
    return r;
}

static inline __attribute__((always_inline))
int read_write(int n)
{
    asm("addl %1, %0" : "+r"(n) : "i"(n));
    return n;
}

static inline __attribute__((always_inline))
int numeric(int n, int fallback)
{
    int out;
    asm("movl %1, %0" : "=r"(out) : "n"(n));
    return out + n + fallback;
}

int evaluate_arguments(int *counter)
{
    int a = add_immediate(-3, (*counter)++);
    int b = numeric(19, (*counter)++);
    return a + b + read_write(9);
}
