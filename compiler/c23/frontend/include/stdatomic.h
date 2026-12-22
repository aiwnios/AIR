#ifndef AIR_CLEAN_STDATOMIC_H
#define AIR_CLEAN_STDATOMIC_H
#include <stdint.h>

#if __STDC_VERSION__ >= 202311L
#define __STDC_VERSION_STDATOMIC_H__ 202311L
#define ATOMIC_CHAR8_T_LOCK_FREE 2
typedef _Atomic(unsigned char) atomic_char8_t;
#endif

typedef enum {
    memory_order_relaxed, memory_order_consume, memory_order_acquire,
    memory_order_release, memory_order_acq_rel, memory_order_seq_cst
} memory_order;

typedef _Atomic(_Bool) atomic_bool;
typedef _Atomic(char) atomic_char;
typedef _Atomic(signed char) atomic_schar;
typedef _Atomic(unsigned char) atomic_uchar;
typedef _Atomic(short) atomic_short;
typedef _Atomic(unsigned short) atomic_ushort;
typedef _Atomic(int) atomic_int;
typedef _Atomic(unsigned int) atomic_uint;
typedef _Atomic(long) atomic_long;
typedef _Atomic(unsigned long) atomic_ulong;
typedef _Atomic(long long) atomic_llong;
typedef _Atomic(unsigned long long) atomic_ullong;
typedef _Atomic(__CHAR16_TYPE__) atomic_char16_t;
typedef _Atomic(__CHAR32_TYPE__) atomic_char32_t;
typedef _Atomic(__WCHAR_TYPE__) atomic_wchar_t;
typedef _Atomic(__SIZE_TYPE__) atomic_size_t;
typedef _Atomic(__PTRDIFF_TYPE__) atomic_ptrdiff_t;
typedef _Atomic(__INTPTR_TYPE__) atomic_intptr_t;
typedef _Atomic(__UINTPTR_TYPE__) atomic_uintptr_t;
typedef _Atomic(intmax_t) atomic_intmax_t;
typedef _Atomic(uintmax_t) atomic_uintmax_t;
typedef _Atomic(int_least8_t) atomic_int_least8_t;
typedef _Atomic(int_least16_t) atomic_int_least16_t;
typedef _Atomic(int_least32_t) atomic_int_least32_t;
typedef _Atomic(int_least64_t) atomic_int_least64_t;
typedef _Atomic(uint_least8_t) atomic_uint_least8_t;
typedef _Atomic(uint_least16_t) atomic_uint_least16_t;
typedef _Atomic(uint_least32_t) atomic_uint_least32_t;
typedef _Atomic(uint_least64_t) atomic_uint_least64_t;
typedef _Atomic(int_fast8_t) atomic_int_fast8_t;
typedef _Atomic(int_fast16_t) atomic_int_fast16_t;
typedef _Atomic(int_fast32_t) atomic_int_fast32_t;
typedef _Atomic(int_fast64_t) atomic_int_fast64_t;
typedef _Atomic(uint_fast8_t) atomic_uint_fast8_t;
typedef _Atomic(uint_fast16_t) atomic_uint_fast16_t;
typedef _Atomic(uint_fast32_t) atomic_uint_fast32_t;
typedef _Atomic(uint_fast64_t) atomic_uint_fast64_t;
typedef struct { atomic_bool __air_set; } atomic_flag;

#define ATOMIC_BOOL_LOCK_FREE 2
#define ATOMIC_CHAR_LOCK_FREE 2
#define ATOMIC_CHAR16_T_LOCK_FREE 2
#define ATOMIC_CHAR32_T_LOCK_FREE 2
#define ATOMIC_WCHAR_T_LOCK_FREE 2
#define ATOMIC_SHORT_LOCK_FREE 2
#define ATOMIC_INT_LOCK_FREE 2
#define ATOMIC_LONG_LOCK_FREE 2
#define ATOMIC_LLONG_LOCK_FREE 2
#define ATOMIC_POINTER_LOCK_FREE 2
#if __STDC_VERSION__ < 202311L
#define ATOMIC_VAR_INIT(value) (value)
#endif
#define ATOMIC_FLAG_INIT {0}

#define atomic_is_lock_free(ptr) __air_atomic_is_lock_free((ptr))
#define atomic_init(ptr, value) __air_atomic_store((ptr), (value), memory_order_relaxed)
#define atomic_load_explicit(ptr, order) __air_atomic_load((ptr), (order))
#define atomic_store_explicit(ptr,value,order) __air_atomic_store((ptr),(value),(order))
#define atomic_exchange_explicit(ptr,value,order) __air_atomic_exchange((ptr),(value),(order))
#define atomic_load(ptr) atomic_load_explicit((ptr),memory_order_seq_cst)
#define atomic_store(ptr,value) atomic_store_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_exchange(ptr,value) atomic_exchange_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_fetch_add_explicit(ptr,value,order) __air_atomic_fetch_add((ptr),(value),(order))
#define atomic_fetch_sub_explicit(ptr,value,order) __air_atomic_fetch_sub((ptr),(value),(order))
#define atomic_fetch_and_explicit(ptr,value,order) __air_atomic_fetch_and((ptr),(value),(order))
#define atomic_fetch_or_explicit(ptr,value,order) __air_atomic_fetch_or((ptr),(value),(order))
#define atomic_fetch_xor_explicit(ptr,value,order) __air_atomic_fetch_xor((ptr),(value),(order))
#define atomic_fetch_add(ptr,value) atomic_fetch_add_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_fetch_sub(ptr,value) atomic_fetch_sub_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_fetch_and(ptr,value) atomic_fetch_and_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_fetch_or(ptr,value) atomic_fetch_or_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_fetch_xor(ptr,value) atomic_fetch_xor_explicit((ptr),(value),memory_order_seq_cst)
#define atomic_compare_exchange_strong_explicit(ptr,expected,desired,success,failure) \
  __air_atomic_compare_exchange((ptr),(expected),(desired),(success),(failure))
#define atomic_compare_exchange_weak_explicit(ptr,expected,desired,success,failure) \
  __air_atomic_compare_exchange((ptr),(expected),(desired),(success),(failure))
#define atomic_compare_exchange_strong(ptr,expected,desired) \
  atomic_compare_exchange_strong_explicit((ptr),(expected),(desired),memory_order_seq_cst,memory_order_seq_cst)
#define atomic_compare_exchange_weak(ptr,expected,desired) \
  atomic_compare_exchange_weak_explicit((ptr),(expected),(desired),memory_order_seq_cst,memory_order_seq_cst)
#define atomic_flag_test_and_set_explicit(ptr,order) atomic_exchange_explicit(&((ptr)->__air_set),1,(order))
#define atomic_flag_clear_explicit(ptr,order) atomic_store_explicit(&((ptr)->__air_set),0,(order))
#define atomic_flag_test_and_set(ptr) atomic_flag_test_and_set_explicit((ptr),memory_order_seq_cst)
#define atomic_flag_clear(ptr) atomic_flag_clear_explicit((ptr),memory_order_seq_cst)
#define atomic_thread_fence(order) __air_atomic_thread_fence((order))
#define atomic_signal_fence(order) __air_atomic_signal_fence((order))
#endif
