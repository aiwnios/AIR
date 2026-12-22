#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t (*cb6_t)(uint64_t, uint64_t, uint64_t,
                          uint64_t, uint64_t, uint64_t);
typedef uint64_t (*cb8_t)(uint64_t, uint64_t, uint64_t, uint64_t,
                          uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*cbv_t)(uint64_t, uint64_t, uint64_t,
                          uint64_t, uint64_t, uint64_t, ...);

static uint64_t target6(uint64_t a, uint64_t b, uint64_t c,
                        uint64_t d, uint64_t e, uint64_t f) {
  return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6;
}

static uint64_t target8(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                        uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
  return target6(a, b, c, d, e, f) + g * 7 + h * 8;
}

static uint64_t target_vararg(uint64_t a, uint64_t b, uint64_t c,
                              uint64_t d, uint64_t e, uint64_t f, ...) {
  va_list ap;
  va_start(ap, f);
  uint64_t g = va_arg(ap, uint64_t);
  double x = va_arg(ap, double);
  uint64_t h = va_arg(ap, uint64_t);
  va_end(ap);
  return target6(a, b, c, d, e, f) + g * 7 + (uint64_t)x * 10 + h * 100;
}

static uint64_t call6_after_xchg(_Atomic uint64_t *slot, uint64_t next, cb6_t fn,
                                 uint64_t a, uint64_t b, uint64_t c,
                                 uint64_t d, uint64_t e, uint64_t f) {
  uint64_t prev = atomic_exchange(slot, next);
  return prev + fn(a, b, c, d, e, f);
}

static uint64_t call8_after_xchg(_Atomic uint64_t *slot, uint64_t next, cb8_t fn,
                                 uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                 uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
  uint64_t prev = atomic_exchange(slot, next);
  return prev + fn(a, b, c, d, e, f, g, h);
}

static uint64_t callv_after_xchg(_Atomic uint64_t *slot, uint64_t next, cbv_t fn,
                                 uint64_t a, uint64_t b, uint64_t c,
                                 uint64_t d, uint64_t e, uint64_t f,
                                 uint64_t g, double x, uint64_t h) {
  uint64_t prev = atomic_exchange(slot, next);
  return prev + fn(a, b, c, d, e, f, g, x, h);
}

static uint64_t call_after_cas(_Atomic uint64_t *slot, uint64_t expect, uint64_t next,
                               cb6_t fn6, cb8_t fn8,
                               uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                               uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
  uint64_t cur = expect;
  if (!atomic_compare_exchange_strong(slot, &cur, next))
    return 0;
  return cur + fn6(a, b, c, d, e, f) + fn8(a, b, c, d, e, f, g, h);
}

int main(void) {
  _Atomic uint64_t slot = 100;
  uint64_t r6 = call6_after_xchg(&slot, 200, target6, 1, 2, 3, 4, 5, 6);
  if (r6 != 191 || atomic_load(&slot) != 200) {
    fprintf(stderr, "call6 failed: r6=%llu slot=%llu\n",
            (unsigned long long)r6, (unsigned long long)atomic_load(&slot));
    return 1;
  }
  uint64_t r8 = call8_after_xchg(&slot, 300, target8, 1, 2, 3, 4, 5, 6, 7, 8);
  if (r8 != 200 + 204 || atomic_load(&slot) != 300) {
    fprintf(stderr, "call8 failed: r8=%llu slot=%llu\n",
            (unsigned long long)r8, (unsigned long long)atomic_load(&slot));
    return 2;
  }
  uint64_t rv = callv_after_xchg(&slot, 400, target_vararg, 1, 2, 3, 4, 5, 6, 7, 9.0, 11);
  if (rv != 300 + 91 + 49 + 90 + 1100 || atomic_load(&slot) != 400) {
    fprintf(stderr, "callv failed: rv=%llu slot=%llu\n",
            (unsigned long long)rv, (unsigned long long)atomic_load(&slot));
    return 3;
  }
  uint64_t rc = call_after_cas(&slot, 400, 500, target6, target8, 1, 2, 3, 4, 5, 6, 7, 8);
  if (rc != 400 + 91 + 204 || atomic_load(&slot) != 500) {
    fprintf(stderr, "call_cas failed: rc=%llu slot=%llu\n",
            (unsigned long long)rc, (unsigned long long)atomic_load(&slot));
    return 4;
  }
  return 0;
}
