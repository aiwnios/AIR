extern int table[4];
extern void replace(int **p);

static inline __attribute__((always_inline))
void *runtime_address(void *p)
{
    asm("leaq %c1(%%rip), %0" : "=r"(p) : "i"(p));
    return p;
}

#if MUTATION
int *unknown(int *dynamic)
{
    int *p = table;
    if (dynamic)
        p = dynamic;
    return runtime_address(&*p);
}
#elif ESCAPE
int *unknown(void)
{
    int *p = table;
    replace(&p);
    return runtime_address(&*p);
}
#elif INDIRECT
void *(*exported)(void *) = runtime_address;
#else
int *unknown(int *p) { return runtime_address(p); }
#endif
