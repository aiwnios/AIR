#ifndef __AIR_MMINTRIN_H
#define __AIR_MMINTRIN_H
/* Native x86-64 vector carriers; MMX arithmetic is not enabled. */
#ifndef __x86_64__
#error "x86 intrinsic types require x86-64"
#endif
typedef int __m64 __attribute__((__vector_size__(8),__may_alias__));
typedef int __m64_u __attribute__((__vector_size__(8),__may_alias__,__aligned__(1)));
#define _mm_empty() __asm__ volatile ("emms" ::: "memory")
#define _m_empty _mm_empty
#endif
