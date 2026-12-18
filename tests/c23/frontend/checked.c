#include <stdckdint.h>
#include <limits.h>
int main(void) {
  unsigned long u;
  long s;
  signed char b;
  int i = 0;
  if (ckd_add(&s, -1L, ULONG_MAX) != 1 || s != -2L) return 1;
  if (ckd_sub(&u, 5UL, 9L) != 1 || u != ULONG_MAX - 3) return 2;
  if (ckd_mul(&u, ULONG_MAX, 3) != 1 || u != ULONG_MAX - 2) return 3;
  if (ckd_mul(&s, LONG_MIN, -1) != 1 || s != LONG_MIN) return 4;
  if (ckd_mul(&s, LONG_MIN, 1) != 0 || s != LONG_MIN) return 5;
  if (ckd_add(&b, 127, 1) != 1 || b != SCHAR_MIN) return 6;
  if (ckd_add(&b, i++, 2) != 0 || b != 2 || i != 1) return 7;
  return 0;
}
