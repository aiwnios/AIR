/* Compile the same upstream xxhash.c twice: once with AIRcc, once with an
 * independent C compiler and -DXXH_NAMESPACE=ref_. See vplan-paired-reduction.md. */
#include <stdint.h>
#include <stdio.h>
#include "xxhash.h"

extern XXH64_hash_t ref_XXH3_64bits_withSeed(const void *, size_t, XXH64_hash_t);
extern XXH128_hash_t ref_XXH3_128bits_withSeed(const void *, size_t, XXH64_hash_t);

int main(void) {
    static unsigned char payload[32768 + 33];
    uint32_t v = 1;
    unsigned comparisons = 0;
    for (size_t i = 0; i < sizeof payload; ++i) {
        v = v * 1664525u + 1013904223u;
        payload[i] = v >> 24;
    }
    for (unsigned seed = 0; seed < 4; ++seed) {
        XXH64_hash_t s = UINT64_C(0xe73cb70d83f2271b) * seed;
        for (unsigned i = 0; i < 8; ++i) {
            unsigned off = (i * 5) % 32;
            const void *p = payload + off;
            for (size_t n = 0; n <= 32768; n += n < 530 ? 1 : n < 2048 ? 7 : 79) {
                XXH128_hash_t ref = ref_XXH3_128bits_withSeed(p, n, s);
                XXH128_hash_t got = XXH3_128bits_withSeed(p, n, s);
                if (got.low64 != ref.low64 || got.high64 != ref.high64 ||
                    XXH3_64bits_withSeed(p, n, s) != ref_XXH3_64bits_withSeed(p, n, s)) {
                    fprintf(stderr, "mismatch: length=%zu offset=%u seed-index=%u\n", n, off, seed);
                    return 1;
                }
                comparisons += 2;
            }
        }
    }
    printf("%u independent upstream 64/128-bit outputs matched\n", comparisons);
    return 0;
}
