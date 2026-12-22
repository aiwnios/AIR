#include <stddef.h>

#if !__has_builtin(__atomic_always_lock_free) || !__has_builtin(__atomic_is_lock_free) || \
    !__has_builtin(__atomic_test_and_set) || !__has_builtin(__atomic_clear) || \
    !__has_builtin(__atomic_thread_fence) || !__has_builtin(__atomic_signal_fence)
#error missing atomic advertisement
#endif

_Static_assert(!__atomic_always_lock_free(0, 0), "zero");
_Static_assert(__atomic_always_lock_free(1, 0), "one");
_Static_assert(__atomic_always_lock_free(2, 0), "two");
_Static_assert(!__atomic_always_lock_free(3, 0), "non-power");
_Static_assert(__atomic_always_lock_free(4, 0), "four");
_Static_assert(__atomic_always_lock_free(8, (void *)0), "eight");
_Static_assert(!__atomic_always_lock_free(16, 0), "unsupported width");
_Static_assert(__atomic_always_lock_free(4, (void *)8), "aligned hint");
_Static_assert(!__atomic_always_lock_free(4, (void *)9), "under-aligned hint");

static unsigned aligned_words[2];
_Static_assert(__atomic_always_lock_free(4, &aligned_words[1]), "aligned array element");

static unsigned pointer_calls, order_calls, query_calls;
static volatile unsigned flags = 0x12345601;
static unsigned shared;
static volatile unsigned lock_word = 0x65432100;
static volatile void *flag_address(void) { ++pointer_calls; return &flags; }
static int load_order(void) { ++order_calls; return __ATOMIC_RELEASE; }
static unsigned *query_pointer(void) { ++query_calls; return &shared; }

_Bool set_on(volatile void *p, int order) { return __atomic_test_and_set(p, order); }
void clear_on(volatile void *p, int order) { __atomic_clear(p, order); }

int flag_values(void) {
    if (!set_on(&flags, __ATOMIC_ACQUIRE) || flags != 0x12345601)
        return 1;
    __atomic_clear(flag_address(), load_order());
    if (flags != 0x12345600 || pointer_calls != 1 || order_calls != 1)
        return 2;
    if (set_on(&flags, __ATOMIC_RELAXED) || flags != 0x12345601)
        return 3;
    if (!__atomic_always_lock_free(4, query_pointer()) || query_calls)
        return 4;
    __atomic_thread_fence(load_order());
    __atomic_signal_fence(load_order());
    return order_calls != 3 ? 5 : 0;
}

_Bool query(size_t n, void *p) { return __atomic_is_lock_free(n, p); }

void *count_locked(void *unused) {
    (void)unused;
    for (unsigned i=0; i<10000; ++i) {
        while (__atomic_test_and_set(&lock_word, __ATOMIC_ACQUIRE)) {}
        ++shared;
        __atomic_clear(&lock_word, __ATOMIC_RELEASE);
    }
    return 0;
}

unsigned count_after(void) { return shared; }
unsigned lock_bytes_after(void) { return lock_word; }
