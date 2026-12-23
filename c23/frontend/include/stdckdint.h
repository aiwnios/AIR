#ifndef __AIRCC_STDCKDINT_H
#define __AIRCC_STDCKDINT_H
#define __STDC_VERSION_STDCKDINT_H__ 202311L

/* Model the mathematical operands as sign and unsigned magnitude. Keeping
   the wrapped magnitude and the carry separately avoids signed overflow,
   including for mixed signed/unsigned arguments at the LP64 boundary. */
static inline _Bool __air_ckd(unsigned long *__out, unsigned long __a,
                              unsigned long __b, _Bool __an, _Bool __bn,
                              unsigned __bits, _Bool __air_signed_result, int __op) {
  _Bool __large = 0, __negative;
  unsigned long __mag;
  if (__op == 2) {
    __large = __b && __a > ~0UL / __b;
    __mag = __a * __b;
    __negative = __an != __bn;
  } else {
    if (__op == 1) __bn = !__bn;
    if (__an == __bn) {
      __mag = __a + __b;
      __large = __mag < __a;
      __negative = __an;
    } else if (__a >= __b) {
      __mag = __a - __b;
      __negative = __an;
    } else {
      __mag = __b - __a;
      __negative = __bn;
    }
  }
  if (!__mag && !__large) __negative = 0;
  *__out = __negative ? 0UL - __mag : __mag;
  if (__large || (__negative && !__air_signed_result)) return 1;
  unsigned long __limit = ~0UL >> (64 - __bits);
  if (__air_signed_result) __limit = (__limit >> 1) + __negative;
  return __mag > __limit;
}

#define __AIR_CKD(R,A,B,OP)                                                \
  ({                                                                     \
    typeof_unqual(R) __air_r = (R);                                       \
    typeof_unqual(A) __air_a = (A);                                       \
    typeof_unqual(B) __air_b = (B);                                       \
    _Bool __air_an = __air_a < 0, __air_bn = __air_b < 0;                  \
    unsigned long __air_am = (unsigned long)__air_a;                      \
    unsigned long __air_bm = (unsigned long)__air_b;                      \
    unsigned long __air_out;                                             \
    _Bool __air_status = __air_ckd(&__air_out,                            \
        __air_an ? 0UL - __air_am : __air_am,                            \
        __air_bn ? 0UL - __air_bm : __air_bm, __air_an, __air_bn,         \
        (unsigned)(sizeof *__air_r * 8),                                \
        (typeof_unqual(*__air_r))-1 < 0, (OP));                           \
    *__air_r = (typeof_unqual(*__air_r))__air_out;                       \
    __air_status;                                                       \
  })
#define ckd_add(R,A,B) __AIR_CKD(R,A,B,0)
#define ckd_sub(R,A,B) __AIR_CKD(R,A,B,1)
#define ckd_mul(R,A,B) __AIR_CKD(R,A,B,2)
#endif
