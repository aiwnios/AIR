#ifndef __AIRCC_STDC_PREDEF_H
#define __AIRCC_STDC_PREDEF_H

/* Linux libc includes this before choosing declarations. The generic glibc
 * implementation assumes that an unknown compiler supplies IEC 60559 real
 * and complex semantics and the default wchar_t encoding. AIR reports target
 * capabilities itself. In particular, do not claim Annex F or Annex G or
 * an invariant wchar_t encoding under -fshort-wchar. */
#endif
