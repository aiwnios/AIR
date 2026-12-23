/* x86 hardware crypto paths, gated by air_cpu_features() in the dispatcher. */
#include "../crypto_impl.h"

#if defined(__x86_64__) && defined(__SSE2__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#include <string.h>

int air_crypto_aesni_available(void) { return 1; }
int air_crypto_sse42_available(void) { return 1; }
int air_crypto_shani_available(void) { return 0; } /* scalar fallback */

#define AIR_AES128_EXPAND(r, rcon)                                     \
  do {                                                                 \
    __m128i t = _mm_aeskeygenassist_si128(k[(r) - 1], (rcon));         \
    t = _mm_shuffle_epi32(t, 0xff);                                    \
    __m128i x = _mm_slli_si128(k[(r) - 1], 4);                         \
    __m128i y = _mm_xor_si128(k[(r) - 1], x);                          \
    x = _mm_slli_si128(x, 4); y = _mm_xor_si128(y, x);                 \
    x = _mm_slli_si128(x, 4); y = _mm_xor_si128(y, x);                 \
    k[(r)] = _mm_xor_si128(y, t);                                      \
  } while (0)

__attribute__((target("aes,sse2")))
void air_aesni_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  __m128i k[11];
  k[0] = _mm_loadu_si128((const __m128i *)key);
  AIR_AES128_EXPAND(1, 0x01);
  AIR_AES128_EXPAND(2, 0x02);
  AIR_AES128_EXPAND(3, 0x04);
  AIR_AES128_EXPAND(4, 0x08);
  AIR_AES128_EXPAND(5, 0x10);
  AIR_AES128_EXPAND(6, 0x20);
  AIR_AES128_EXPAND(7, 0x40);
  AIR_AES128_EXPAND(8, 0x80);
  AIR_AES128_EXPAND(9, 0x1b);
  AIR_AES128_EXPAND(10, 0x36);
#undef AIR_AES128_EXPAND
  __m128i m = _mm_xor_si128(_mm_loadu_si128((const __m128i *)in), k[0]);
  for (unsigned r = 1; r < 10; ++r) m = _mm_aesenc_si128(m, k[r]);
  m = _mm_aesenclast_si128(m, k[10]);
  _mm_storeu_si128((__m128i *)out, m);
}

__attribute__((target("sse4.2")))
uint32_t air_sse42_crc32c(const uint8_t *data, size_t len) {
  uint32_t crc = ~0u;
  while (len >= 8) {
    uint64_t w;
    memcpy(&w, data, 8);
    crc = (uint32_t)_mm_crc32_u64(crc, w);
    data += 8; len -= 8;
  }
  while (len--) crc = _mm_crc32_u8(crc, *data++);
  return ~crc;
}

void air_shani_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  air_scalar_sha256(data, len, out);
}

#else

int air_crypto_aesni_available(void) { return 0; }
int air_crypto_sse42_available(void) { return 0; }
int air_crypto_shani_available(void) { return 0; }
void air_aesni_aes128_encrypt(const uint8_t k[16], const uint8_t i[16], uint8_t o[16]) { air_scalar_aes128_encrypt(k, i, o); }
uint32_t air_sse42_crc32c(const uint8_t *d, size_t n) { return air_scalar_crc32c(d, n); }
void air_shani_sha256(const uint8_t *d, size_t n, uint8_t o[32]) { air_scalar_sha256(d, n, o); }

#endif
