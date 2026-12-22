#pragma once
#include <stddef.h>
#include <stdint.h>

/* Expand the little-endian CArcCompress envelope. Caller owns *out. */
int hcrt_expand(const uint8_t *raw, size_t size, uint8_t **out, size_t *expanded);
