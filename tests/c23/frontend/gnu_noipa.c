extern int external_target(void);

#ifndef BARRIER
# define BARRIER [[gnu::noipa]]
#endif

BARRIER static void empty(void) {}
void caller_empty(void) { empty(); }

BARRIER static inline int truth(void) { return 1; }
int caller_truth(void) {
    if (truth()) return 3;
    return 7;
}

BARRIER static int private_bool(_Bool value) {
    if (value) return 19;
    return 35;
}
int caller_bool(void) { return private_bool(1); }

BARRIER static inline int forwarder(void) { return external_target(); }
[[gnu::section(".init.text")]] int caller_forwarder(void) { return forwarder(); }

BARRIER static int plain_helper(void) { return 11; }
[[gnu::section(".init.text")]] int caller_section(void) { return plain_helper(); }

BARRIER __attribute__((always_inline, gnu_inline)) extern inline int explicit_inline(void) {
    return 13;
}
int caller_explicit(void) { return explicit_inline(); }
