#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../runtime/crypto/crypto_impl.h"

static int hexeq(const uint8_t *got, const char *want, size_t n) {
  static const char h[] = "0123456789abcdef";
  for (size_t i = 0; i < n; ++i) {
    if (h[got[i] >> 4] != want[2*i] || h[got[i] & 15] != want[2*i+1]) return 0;
  }
  return 1;
}

int main(void) {
  static const uint8_t key[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
  static const uint8_t in[16] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
                                0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
  uint8_t a[16], b[16];
  air_scalar_aes128_encrypt(key, in, a);
  air_aes128_encrypt(key, in, b);
  assert(!memcmp(a, b, 16));
  assert(hexeq(a, "69c4e0d86a7b0430d8cdb78070b4c55a", 16)); /* FIPS-197 */

  uint8_t s1[32], s2[32];
  air_scalar_sha256((const uint8_t *)"abc", 3, s1);
  air_sha256((const uint8_t *)"abc", 3, s2);
  assert(!memcmp(s1, s2, 32));
  assert(hexeq(s1, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32));

  const uint8_t check[] = "123456789";
  uint32_t c1 = air_scalar_crc32c(check, 9), c2 = air_crc32c(check, 9);
  assert(c1 == c2 && c1 == 0xe3069283u); /* Castagnoli check value */

  puts("crypto passed");
  return 0;
}
