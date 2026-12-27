#ifndef AIR_C23_CPUID_H
#define AIR_C23_CPUID_H
#if !defined(__x86_64__)
#error "<cpuid.h> requires the x86-64 target"
#endif

/* Architectural CPUID queries; no ISA extension is needed on x86-64.
   The four output operands may be signed or unsigned 32-bit lvalues. */
#define __cpuid_count(leaf, subleaf, a, b, c, d)                           \
  __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)       \
                       : "0"(leaf), "2"(subleaf))
#define __cpuid(leaf, a, b, c, d) __cpuid_count(leaf, 0, a, b, c, d)

static __inline__ unsigned int __get_cpuid_max(unsigned int ext, unsigned int *signature) {
    unsigned int a, b, c, d;
    __cpuid(ext, a, b, c, d);
    if (signature) *signature = b;
    return a;
}

static __inline__ int __get_cpuid_count(unsigned int leaf, unsigned int subleaf,
                                        unsigned int *a, unsigned int *b,
                                        unsigned int *c, unsigned int *d) {
    unsigned int top = __get_cpuid_max(leaf & 0x80000000u, (unsigned int *)0);
    if (!top || leaf > top) return 0;
    __cpuid_count(leaf, subleaf, *a, *b, *c, *d);
    return 1;
}

static __inline__ int __get_cpuid(unsigned int leaf, unsigned int *a, unsigned int *b,
                                  unsigned int *c, unsigned int *d) {
    return __get_cpuid_count(leaf, 0, a, b, c, d);
}
#endif
