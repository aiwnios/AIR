/* Pull in glibc features.h and its compiler-predefinition hook, if available.
 * This must neither issue a reserved-name error nor advertise floating-point
 * guarantees that the original frontend/backend have not implemented. */
#include <stdio.h>
#if defined(__STDC_IEC_559__) || defined(__STDC_IEC_60559_BFP__) ||     defined(__STDC_IEC_559_COMPLEX__) || defined(__STDC_IEC_60559_COMPLEX__)
#error unsupported IEC 60559 capability reported by system header
#endif
#if __STDC_HOSTED__ != 1 || __STDC_VERSION__ != 202311L
#error standard definitions lost while including system header
#endif
int bootstrap_kept_truthful_predefines;
