static unsigned long load(const unsigned long *p) {
    unsigned long v;
    switch (sizeof(*p)) {
    case 2: __asm__ volatile ("movw %1,%0" : "=r"(v) : "m"(*p)); break;
    case 4: __asm__ volatile ("movl %1,%0" : "=r"(v) : "m"(*p)); break;
    case 8: __asm__ volatile ("movq %1,%0" : "=r"(v) : "m"(*p)); break;
    default: __asm__ volatile (".error \"dead switch default\"");
    }
    return v;
}

static int fallthrough(void) {
    int v=0;
    switch(-2) {
    case 3: return 100;
    case -4 ... -2:
    case -1: v=5;
    default: v+=3;
    }
    return v;
}

static int external_entry(void) {
    goto entry;
    switch (1) {
    case 2: entry: return 19;
    default: return 0;
    }
}

/* Keep the Linux CAS pattern: the live case ties EAX, reports flags
   separately, and writes back the actual value on failure. */
static _Bool compare_exchange(volatile unsigned *ptr, unsigned *expected,
                              unsigned value) {
    unsigned old=*expected;
    _Bool ok;
    switch (sizeof(*ptr)) {
    case 1:
        __asm__ volatile ("lock; cmpxchgb %[new], %[ptr]; sete %b0"
            : "=q"(ok), [ptr] "+m"(*(volatile unsigned char *)ptr), "+a"(old)
            : [new] "q"(value) : "memory");
        break;
    case 4:
        __asm__ volatile ("lock; cmpxchgl %[new], %[ptr]; sete %b0"
            : "=q"(ok), [ptr] "+m"(*ptr), "+a"(old)
            : [new] "r"(value) : "memory");
        break;
    default: __builtin_unreachable();
    }
    if (!ok) *expected=old;
    return ok;
}

int main(void) {
    unsigned long n=12345678;
    volatile unsigned actual=0xdeadbeefU;
    unsigned expected=42;
    if (compare_exchange(&actual,&expected,18) || expected!=0xdeadbeefU) return 2;
    if (!compare_exchange(&actual,&expected,18) || expected!=0xdeadbeefU || actual!=18) return 3;
    return load(&n)!=n || fallthrough()!=8 || external_entry()!=19;
}
