#include "abi.h"
#include <stdio.h>

__attribute__((noinline)) int exercise(uint64_t k) {
    /* Odd eightbyte local shifts the raw frame cursor to 8 mod 16 so any
     * underaligned private result slot lands on 8 or 24 mod 32. */
    volatile uint64_t pad = k;
    float f = (float)(pad & 255u);

    /* Directly take the address of an array member inside a returned
     * register-class wrapper without copying into a named local first. */
    if (observe_ymm_ptr(make_ymm_arr(f).a, f)) return 10;
    if (observe_ymm_ptr(&make_ymm_arr(f + 1.0f).a[0], f + 1.0f)) return 11;
    if (observe_ymm_float_ptr(make_ymm_union(f + 2.0f).a, f + 2.0f)) return 12;
    if (observe_ymm_float_ptr(
            ((k & 1u) ? make_ymm_union(f + 3.0f) : make_ymm_union(f + 4.0f)).a,
            (k & 1u) ? f + 3.0f : f + 4.0f))
        return 13;
    if (observe_xmm_ptr(make_xmm_arr(f + 5.0f).a, f + 5.0f)) return 14;
    if (observe_pair16_ptr(make_pair16_arr(k).a, k)) return 15;

    /* Ordinary value-captured YMM returns and by-value parameter proving. */
    YmmWrap w = make_ymm_wrap(k);
    if (!aligned_to(&w, 32)) return 20;
    uint64_t lanes[4];
    _mm256_storeu_si256((__m256i *)lanes, w.v);
    for (int i = 0; i < 4; ++i)
        if (lanes[i] != k + (uint64_t)i) return 21;

    YmmArr a = make_ymm_arr(f);
    YmmUnion u = make_ymm_union(f + 10.0f);
    if (observe_ymm_ptr(prove_ymm(a, u, 3).a, 2.0f * f + 13.0f)) return 22;
    if (observe_ymm_ptr(host_ymm(a, u, 5.0f).a, f + 15.0f)) return 23;

    Pair16Arr p = make_pair16_arr(k);
    if (observe_pair16_ptr(prove_pair16(p, 7).a, k + 7)) return 24;

    return pad != k ? 99 : 0;
}

int main(void) { return phases(); }
