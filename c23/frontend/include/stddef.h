/* A libc header may request just one typedef. A later normal inclusion must
 * still provide max_align_t and the other standard names. */
#if !defined(__need_ptrdiff_t) && !defined(__need_size_t) && !defined(__need_wchar_t) && !defined(__need_wint_t) && !defined(__need_NULL) && !defined(__need_max_align_t) && !defined(__need_offsetof)
#define __AIR_STDDEF_ALL 1
#endif

#if defined(__AIR_STDDEF_ALL) || defined(__need_ptrdiff_t)
#ifndef __AIR_PTRDIFF_DEFINED
#define __AIR_PTRDIFF_DEFINED 1
typedef __PTRDIFF_TYPE__ ptrdiff_t;
#endif
#endif
#if defined(__AIR_STDDEF_ALL) || defined(__need_size_t)
#ifndef __AIR_SIZE_DEFINED
#define __AIR_SIZE_DEFINED 1
typedef __SIZE_TYPE__ size_t;
#endif
#endif
#if defined(__AIR_STDDEF_ALL) || defined(__need_wchar_t)
#ifndef __AIR_WCHAR_DEFINED
#define __AIR_WCHAR_DEFINED 1
typedef __WCHAR_TYPE__ wchar_t;
#endif
#endif
#ifdef __need_wint_t
#ifndef __AIR_WINT_DEFINED
#define __AIR_WINT_DEFINED 1
typedef __WINT_TYPE__ wint_t;
#endif
#endif
#if defined(__AIR_STDDEF_ALL) || defined(__need_NULL)
#undef NULL
#define NULL ((void *)0)
#endif
#if defined(__AIR_STDDEF_ALL) || defined(__need_offsetof)
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif
#if defined(__need_max_align_t) || (defined(__AIR_STDDEF_ALL) && __STDC_VERSION__ >= 201112L)
#ifndef __AIR_MAX_ALIGN_DEFINED
#define __AIR_MAX_ALIGN_DEFINED 1
/* SysV AMD64: long double has 16-byte alignment. */
typedef struct { long long __ll; long double __ld; } max_align_t;
#endif
#endif
#if defined(__AIR_STDDEF_ALL) && __STDC_VERSION__ >= 202311L
#ifndef __STDC_VERSION_STDDEF_H__
#define __STDC_VERSION_STDDEF_H__ 202311L
typedef typeof(nullptr) nullptr_t;
/* No runtime helper: the intrinsic terminates the current IR block. */
#define unreachable() __builtin_unreachable()
#endif
#endif

#undef __need_size_t
#undef __need_ptrdiff_t
#undef __need_wchar_t
#undef __need_wint_t
#undef __need_NULL
#undef __need_max_align_t
#undef __need_offsetof
#undef __AIR_STDDEF_ALL
