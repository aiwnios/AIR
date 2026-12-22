#include <fenv.h>
#include <float.h>
#ifdef EXPECT_FLAG
#ifndef __SUPPORT_SNAN__
#error signaling mode not advertised
#endif
#else
#ifdef __SUPPORT_SNAN__
#error explicit negative signaling option did not take effect
#endif
#endif
static_assert(_Generic(FLT_SNAN,float:1,default:0));
static_assert(_Generic(DBL_SNAN,double:1,default:0));
static_assert(_Generic(LDBL_SNAN,long double:1,default:0));
static volatile float f32 = FLT_SNAN;
static volatile double f64 = DBL_SNAN;
static volatile long double f80 = LDBL_SNAN;
#define TRAPS(v) (feclearexcept(FE_ALL_EXCEPT), (v) += (v), fetestexcept(FE_INVALID))
int main(void) {
  return !(__builtin_isnan(FLT_SNAN) && __builtin_isnan(DBL_SNAN) &&
           __builtin_isnan(LDBL_SNAN) && TRAPS(f32) && TRAPS(f64) && TRAPS(f80));
}
