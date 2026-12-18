#include <limits.h>
#include <stddef.h>
#include <stdint.h>
static_assert(__STDC_VERSION_STDINT_H__ == 202311L);
static_assert(__STDC_VERSION_LIMITS_H__ == 202311L);
static_assert(BITINT_MAXWIDTH == 128);
static_assert(INTMAX_MIN == (-9223372036854775807L - 1));
static_assert(INT_FAST16_WIDTH == sizeof(int_fast16_t) * CHAR_BIT);
static_assert(UINT8_C(1) == 1 && UINTMAX_C(0xff) == 255);
static_assert(UINTPTR_MAX == SIZE_MAX);
static_assert(_Generic(UINT16_MAX, int: 1, default: 0));
static_assert(_Generic(INT64_C(1), long: 1, default: 0));
static_assert(_Generic(UINT32_C(1), unsigned int: 1, default: 0));
static_assert(alignof(max_align_t) == 16);
struct Nested {
  int a;
  struct {
    long b;
  } n[2];
};
static_assert(offsetof(struct Nested, n[1].b) == 16);
static_assert(sizeof(nullptr_t) == sizeof(void *));
int main(void) {
  int_fast16_t x = 3;
  return x == 3 ? 0 : 1;
}
