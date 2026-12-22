#if !__has_attribute(weak) || !__has_attribute(alias)
#error missing implemented linkage attributes
#endif

extern int optional_data __attribute__((weak));
extern int optional_call(int) __attribute__((weak));
static int *const optional_address = &optional_data;

int weak_function(int);
__attribute__((__weak__)) int weak_function(int value) { return value + 5; }
int weak_data __attribute__((weak)) = 7;

int weak_alias(int value) __attribute__((weak, alias("local_target")));
int alias_chain(int value) __attribute__((alias("weak_alias")));
static inline int local_target(int value) { return value * 3; }
static int local_alias(int value) __attribute__((alias("local_target")));

static long object_target __asm__("data_body") __attribute__((section(".data.alias_test"))) = 13;
extern long object_weak __attribute__((__alias__("data_body"), __weak__, section(".data.alias_test")));
extern long object_chain __attribute__((alias("object_weak")));
static long local_object_alias __attribute__((alias("data_body")));

static _Thread_local int tls_target = 44;
extern _Thread_local int tls_alias __attribute__((alias("tls_target")));

static inline int retained_target(void) { return 101; }
int retained_alias(void) __attribute__((alias("retained_target"), retain));

/* The x86 PVH kernel's zero-argument syscall stub uses this shape:
   the wrapper receives pt_regs, while its aliasee takes no arguments.
   Binding creates no ABI-adapting thunk; the target just ignores the GPR. */
struct pt_regs { unsigned long ax; };
static inline long noarg_body(void) { return 23; }
long noarg_stub(const struct pt_regs *) __attribute__((alias("noarg_body")));

int optional_score(void) {
    return (optional_address ? *optional_address : 0) +
           (optional_call ? optional_call(4) : 0);
}
int weak_score(void) { return weak_function(10) + weak_data; }
int alias_score(void) { return weak_alias(3) + alias_chain(4) + local_alias(5); }
long data_score(void) {
    object_chain += 10;
    return object_weak + object_chain + local_object_alias;
}
int tls_score(void) {
    ++tls_alias;
    return tls_target + tls_alias;
}
