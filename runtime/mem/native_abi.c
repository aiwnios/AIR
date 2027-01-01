/* Private AIRcc hosted/freestanding opt-in bulk runtime ABI.
 * Do not provide memcpy/memmove/memset standard spellings in this archive. */
#include "mem_impl.h"
#if defined(__GNUC__) || defined(__clang__)
#define AIRCC_PRIVATE __attribute__((visibility("hidden")))
#else
#define AIRCC_PRIVATE
#endif
AIRCC_PRIVATE void *__aircc_memcpy_v1(void *d,const void *s,size_t n){return air_memcpy(d,s,n);}
AIRCC_PRIVATE void *__aircc_memmove_v1(void *d,const void *s,size_t n){return air_memmove(d,s,n);}
AIRCC_PRIVATE void *__aircc_memset_v1(void *d,int c,size_t n){return air_memset(d,c,n);}
