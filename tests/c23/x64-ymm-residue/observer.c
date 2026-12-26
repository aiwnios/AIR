#include "abi.h"
#include <stdio.h>

int aligned_to(const void *p, size_t align) {
    return !((uintptr_t)p & (align - 1u));
}

void observe_aligned(const void *p, size_t align) {
    if (!aligned_to(p, align)) {
        fprintf(stderr, "observer: misaligned object %p want=%zu residue=%lu\n",
                p, align, (unsigned long)((uintptr_t)p & (align - 1u)));
        __builtin_trap();
    }
}

/* Hardware aligned vector loads catch any underalignment in addition to
 * explicit pointer residue checks. */
__attribute__((noinline)) int observe_ymm_ptr(const __m256 *p, float base) {
    if (!aligned_to(p, 32)) {
        fprintf(stderr, "ymm ptr misaligned: %p mod32=%lu\n",
                (const void *)p, (unsigned long)((uintptr_t)p & 31u));
        return 1;
    }
    __m256 v = _mm256_load_ps((const float *)p);
    float lanes[8];
    _mm256_storeu_ps(lanes, v);
    for (int i = 0; i < 8; ++i)
        if (lanes[i] != base + (float)i) return 2;
    return 0;
}

__attribute__((noinline)) int observe_ymm_float_ptr(const float *p, float base) {
    if (!aligned_to(p, 32)) {
        fprintf(stderr, "ymm float ptr misaligned: %p mod32=%lu\n",
                (const void *)p, (unsigned long)((uintptr_t)p & 31u));
        return 1;
    }
    __m256 v = _mm256_load_ps(p);
    float lanes[8];
    _mm256_storeu_ps(lanes, v);
    for (int i = 0; i < 8; ++i)
        if (lanes[i] != base + (float)i) return 2;
    return 0;
}

__attribute__((noinline)) int observe_xmm_ptr(const __m128 *p, float base) {
    if (!aligned_to(p, 16)) {
        fprintf(stderr, "xmm ptr misaligned: %p mod16=%lu\n",
                (const void *)p, (unsigned long)((uintptr_t)p & 15u));
        return 1;
    }
    __m128 v = _mm_load_ps((const float *)p);
    float lanes[4];
    _mm_storeu_ps(lanes, v);
    for (int i = 0; i < 4; ++i)
        if (lanes[i] != base + (float)i) return 2;
    return 0;
}

__attribute__((noinline)) int observe_pair16_ptr(const uint64_t *p, uint64_t base) {
    if (!aligned_to(p, 16)) {
        fprintf(stderr, "pair16 ptr misaligned: %p mod16=%lu\n",
                (const void *)p, (unsigned long)((uintptr_t)p & 15u));
        return 1;
    }
    return (p[0] != base || p[1] != base + 1) ? 2 : 0;
}

__attribute__((noinline)) YmmArr host_ymm(YmmArr w, YmmUnion u, float k) {
    observe_aligned(w.a, 32);
    observe_aligned(u.a, 32);
    __m256 a = _mm256_load_ps((const float *)w.a);
    __m256 b = _mm256_load_ps(u.a);
    YmmArr out;
    out.a[0] = _mm256_add_ps(_mm256_add_ps(a, _mm256_sub_ps(b, a)), _mm256_set1_ps(k));
    return out;
}
