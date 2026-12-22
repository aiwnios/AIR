/* air_cpu_features() dispatcher for crypto primitives. */
#include "crypto_impl.h"

#include "air/cpu.h"

void air_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  unsigned f = air_cpu_features();
  if ((f & AIR_CPU_AES) && air_crypto_aesni_available())
    air_aesni_aes128_encrypt(key, in, out);
  else
    air_scalar_aes128_encrypt(key, in, out);
}

void air_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  unsigned f = air_cpu_features();
  if ((f & AIR_CPU_SHA) && air_crypto_shani_available())
    air_shani_sha256(data, len, out);
  else
    air_scalar_sha256(data, len, out);
}

uint32_t air_crc32c(const uint8_t *data, size_t len) {
  unsigned f = air_cpu_features();
  if ((f & AIR_CPU_SSE4_2) && air_crypto_sse42_available())
    return air_sse42_crc32c(data, len);
  return air_scalar_crc32c(data, len);
}
