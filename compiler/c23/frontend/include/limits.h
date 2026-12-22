#ifndef AIR_CLEAN_LIMITS_H
#define AIR_CLEAN_LIMITS_H
#if !defined(__LP64__) || __SIZEOF_LONG__ != 8 || __SIZEOF_POINTER__ != 8 || __CHAR_BIT__ != 8
#error AIR integer headers require the LP64 target data model
#endif
/* Glibc's <limits.h> issues #include_next <limits.h> when __GNUC__ is defined
   unless _GCC_LIMITS_H_ is already set; avert lookup past /usr/include. */
#if defined(__GNUC__) && !defined(_GCC_LIMITS_H_)
#define _GCC_LIMITS_H_
#endif
#if __STDC_HOSTED__ && __has_include_next(<limits.h>)
#include_next <limits.h>
#endif

#undef CHAR_BIT
#define CHAR_BIT 8
#undef SCHAR_MAX
#define SCHAR_MAX 127
#undef SCHAR_MIN
#define SCHAR_MIN (-SCHAR_MAX - 1)
#undef UCHAR_MAX
#define UCHAR_MAX 255
#undef SHRT_MAX
#define SHRT_MAX 32767
#undef SHRT_MIN
#define SHRT_MIN (-SHRT_MAX - 1)
#undef USHRT_MAX
#define USHRT_MAX 65535
#undef INT_MAX
#define INT_MAX 2147483647
#undef INT_MIN
#define INT_MIN (-INT_MAX - 1)
#undef UINT_MAX
#define UINT_MAX 4294967295U
#undef LONG_MAX
#define LONG_MAX 9223372036854775807L
#undef LONG_MIN
#define LONG_MIN (-LONG_MAX - 1L)
#undef ULONG_MAX
#define ULONG_MAX 18446744073709551615UL
#undef LLONG_MAX
#define LLONG_MAX 9223372036854775807LL
#undef LLONG_MIN
#define LLONG_MIN (-LLONG_MAX - 1LL)
#undef ULLONG_MAX
#define ULLONG_MAX 18446744073709551615ULL
#undef CHAR_MIN
#undef CHAR_MAX
#ifdef __CHAR_UNSIGNED__
#define CHAR_MIN 0
#define CHAR_MAX UCHAR_MAX
#else
#define CHAR_MIN SCHAR_MIN
#define CHAR_MAX SCHAR_MAX
#endif
#ifndef MB_LEN_MAX
#define MB_LEN_MAX 16
#endif
#if __STDC_VERSION__ >= 202311L
#undef __STDC_VERSION_LIMITS_H__
#define __STDC_VERSION_LIMITS_H__ 202311L
#undef BOOL_MAX
#define BOOL_MAX 1
#undef BOOL_WIDTH
#define BOOL_WIDTH 1
#undef CHAR_WIDTH
#define CHAR_WIDTH 8
#undef SCHAR_WIDTH
#define SCHAR_WIDTH 8
#undef UCHAR_WIDTH
#define UCHAR_WIDTH 8
#undef SHRT_WIDTH
#define SHRT_WIDTH 16
#undef USHRT_WIDTH
#define USHRT_WIDTH 16
#undef INT_WIDTH
#define INT_WIDTH 32
#undef UINT_WIDTH
#define UINT_WIDTH 32
#undef LONG_WIDTH
#define LONG_WIDTH 64
#undef ULONG_WIDTH
#define ULONG_WIDTH 64
#undef LLONG_WIDTH
#define LLONG_WIDTH 64
#undef ULLONG_WIDTH
#define ULLONG_WIDTH 64
#undef BITINT_MAXWIDTH
#define BITINT_MAXWIDTH __BITINT_MAXWIDTH__
#endif
#endif
