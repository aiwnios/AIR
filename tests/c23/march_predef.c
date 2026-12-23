#ifndef __SSE2__
#error x86-64 baseline must define __SSE2__
#endif
#ifdef NO_AVX
#ifdef __AVX__
#error -mno-avx must clear __AVX__
#endif
#ifdef __AVX2__
#error -mno-avx must clear __AVX2__
#endif
#endif
int march_predef(void) { return 0; }
