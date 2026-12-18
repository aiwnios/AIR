/* Header-style storage must not introduce dynamic relocations unless it
   actually belongs to a live definition or retention contract. */
static inline const char *dead_header(unsigned option) {
    static const char *const dead_table[] = {"dead_block_string_a", "dead_block_string_b"};
    return dead_table[option];
}

#ifndef TEST_LIVE
int main(void) { return 0; }
#else
static const char * const *table(void) {
    static const char *const referenced_table[] = {"alpha", "beta"};
    return referenced_table;
}
static int transitive(void) {
    static int target = 17;
    static int * const link = &target;
    return *link;
}
static __attribute__((always_inline)) inline int cloned(int immediate) {
    static int cloned_data = 41;
    int result;
    __asm__("movl %a[data], %[out]; addl %[amount], %[out]"
            : [out] "=r"(result)
            : [amount] "i"(immediate), [data] "i"(&cloned_data) : "cc");
    return result;
}
/* None requires the owner to be emitted as a function. */
static inline void storage_owner(void) {
    static int from_raw __asm__("scope_raw_anchor") = 29;
    static int from_extern __asm__("scope_extern_anchor") = 37;
    static int explicit_used __attribute__((used)) = 53;
    static int explicit_retain __attribute__((retain)) = 59;
    static int own_section __attribute__((section(".data.scope_probe"))) = 67;
}
extern int scope_extern_anchor;
__asm__(".pushsection .rodata.scope_names,\"a\"\n"
        ".globl scope_raw_offset\n"
        "scope_raw_offset: .long scope_raw_anchor - .\n"
        ".popsection");
extern int scope_raw_offset;
static int concrete(void) {
    const unsigned long place=(unsigned long)&scope_raw_offset;
    return *(const int *)(place+scope_raw_offset);
}
int main(void) {
    const char * const *p = table();
    return p[0][0]!='a' || p[1][0]!='b' || transitive()!=17 ||
           cloned(1)!=42 || concrete()!=29 || scope_extern_anchor!=37;
}
#endif
