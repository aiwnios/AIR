#ifndef TEST_X64_YMM_RESIDUE_H
#define TEST_X64_YMM_RESIDUE_H
#include <immintrin.h>
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>

/* All five types return in registers under x86-64 SysV ABI:
 * - YmmArr, YmmUnion, YmmWrap -> YMM0 (AIR_ABI_AVX256, align 32)
 * - XmmArr                    -> XMM0 (AIR_ABI_SSE128, align 16)
 * - Pair16Arr                 -> RAX:RDX (INTEGER|INTEGER, align 16) */
typedef struct { __m256 a[1]; } YmmArr;
typedef union { __m256 v; float a[2]; } YmmUnion;
typedef struct { __m256i v; } YmmWrap;
typedef struct { __m128 a[1]; } XmmArr;
typedef struct { alignas(16) uint64_t a[2]; } Pair16Arr;

static_assert(sizeof(YmmArr) == 32 && alignof(YmmArr) == 32);
static_assert(sizeof(YmmUnion) == 32 && alignof(YmmUnion) == 32);
static_assert(sizeof(YmmWrap) == 32 && alignof(YmmWrap) == 32);
static_assert(sizeof(XmmArr) == 16 && alignof(XmmArr) == 16);
static_assert(sizeof(Pair16Arr) == 16 && alignof(Pair16Arr) == 16);

int aligned_to(const void *p, size_t align);
void observe_aligned(const void *p, size_t align);
int observe_ymm_ptr(const __m256 *p, float base);
int observe_ymm_float_ptr(const float *p, float base);
int observe_xmm_ptr(const __m128 *p, float base);
int observe_pair16_ptr(const uint64_t *p, uint64_t base);

int exercise(uint64_t k);
int phases(void);

YmmArr make_ymm_arr(float k);
YmmUnion make_ymm_union(float k);
YmmWrap make_ymm_wrap(uint64_t k);
XmmArr make_xmm_arr(float k);
Pair16Arr make_pair16_arr(uint64_t k);

YmmArr prove_ymm(YmmArr w, YmmUnion u, uint64_t k);
Pair16Arr prove_pair16(Pair16Arr p, uint64_t k);
YmmArr host_ymm(YmmArr w, YmmUnion u, float k);
#endif
