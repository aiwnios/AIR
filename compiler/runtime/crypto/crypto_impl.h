/* Per-ISA crypto entry points. */
#pragma once
#include <stddef.h>
#include <stdint.h>

void air_scalar_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void air_scalar_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
uint32_t air_scalar_crc32c(const uint8_t *data, size_t len);

void air_aesni_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void air_shani_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
uint32_t air_sse42_crc32c(const uint8_t *data, size_t len);
int air_crypto_aesni_available(void);
int air_crypto_shani_available(void);
int air_crypto_sse42_available(void);

void air_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void air_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
uint32_t air_crc32c(const uint8_t *data, size_t len);
