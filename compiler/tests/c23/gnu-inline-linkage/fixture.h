extern inline __attribute__((gnu_inline)) int external_default(int v){return v+10;}
extern inline __attribute__((__gnu_inline__,always_inline)) int required_inline(int v){return v+20;}
extern inline __attribute__((__gnu_inline__,always_inline)) unsigned long flags(void) {
    unsigned long fl;
    asm volatile("pushf; pop %0" : "=rm"(fl) : : "memory");
    return fl;
}
