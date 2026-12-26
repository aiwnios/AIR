#include "abi.h"

__attribute__((noinline)) YmmArr make_ymm_arr(float k) {
    YmmArr r;
    float lanes[8];
    for (int i = 0; i < 8; ++i) lanes[i] = k + (float)i;
    r.a[0] = _mm256_loadu_ps(lanes);
    observe_aligned(r.a, 32);
    return r;
}

__attribute__((noinline)) YmmUnion make_ymm_union(float k) {
    YmmUnion r;
    float lanes[8];
    for (int i = 0; i < 8; ++i) lanes[i] = k + (float)i;
    r.v = _mm256_loadu_ps(lanes);
    observe_aligned(r.a, 32);
    return r;
}

__attribute__((noinline)) YmmWrap make_ymm_wrap(uint64_t k) {
    YmmWrap r;
    uint64_t lanes[4] = { k, k + 1, k + 2, k + 3 };
    r.v = _mm256_loadu_si256((const __m256i *)lanes);
    observe_aligned(&r, 32);
    return r;
}

__attribute__((noinline)) XmmArr make_xmm_arr(float k) {
    XmmArr r;
    float lanes[4] = { k, k + 1.0f, k + 2.0f, k + 3.0f };
    r.a[0] = _mm_loadu_ps(lanes);
    observe_aligned(r.a, 16);
    return r;
}

__attribute__((noinline)) Pair16Arr make_pair16_arr(uint64_t k) {
    Pair16Arr r = { .a = { k, k + 1 } };
    observe_aligned(r.a, 16);
    return r;
}

/* Under -fconserve-stack, taking the address of YMM parameters observes their
 * ABI-owned incoming homes directly. Also verify an ordinary 8-byte local in
 * the same frame stays 8-byte aligned (guards against non-multiple-of-16
 * frame slot accounting). */
__attribute__((noinline)) YmmArr prove_ymm(YmmArr w, YmmUnion u, uint64_t k) {
    uint64_t local = k;
    observe_aligned(&local, 8);
    observe_aligned(&w, 32);
    observe_aligned(w.a, 32);
    observe_aligned(&u, 32);
    observe_aligned(u.a, 32);
    w.a[0] = _mm256_add_ps(w.a[0], _mm256_set1_ps(u.a[0] + (float)local));
    return w;
}

__attribute__((noinline)) Pair16Arr prove_pair16(Pair16Arr p, uint64_t k) {
    observe_aligned(&p, 16);
    observe_aligned(p.a, 16);
    p.a[0] += k;
    p.a[1] += k;
    return p;
}
