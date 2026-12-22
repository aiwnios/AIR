#include "abi.h"
#include <float.h>
_Static_assert(sizeof(long double)==8 && LDBL_MANT_DIG==53);
_Static_assert(!__builtin_types_compatible_p(double,long double));
#define L64_PREFIX host
#include "operations.inc"

#define L64_ARGS 0.5L,2.0L,3.0L,4.0L,5.0L,6.0L,7.0L,8.0L,9.0L,10.0L
int main(void) {
    int from_air=air_check_host();
    if(from_air)return 10+from_air;
    if(air_direct(1.25f,2.0,3.25L)!=7.75L)return 31;
    struct l64_pair p=air_pair((struct l64_pair){1.5L,2.5L},(struct l64_mixed){4,3.5L});
    if(p.x!=5.5L||p.y!=6.0L)return 32;
    struct l64_mixed m=air_mixed((struct l64_mixed){6,7.125L});
    if(m.tag!=8||m.x!=7.0L)return 33;
    struct l64_large box=air_large((struct l64_large){{1.0L,2.0L,3.0L}});
    if(box.x[2]!=6.0L)return 34;
    l64_complex c=air_complex(__builtin_complex(4.0L,5.0L));
    if(__builtin_creall(c)!=6.0L||__builtin_cimagl(c)!=2.0L)return 35;
    if(air_var(2,0.5L,2.0L,2.0,(struct l64_pair){3.0L,4.0L},(struct l64_mixed){5,6.0L})!=447.75L)
        return 37;
    /* Seven SSE slots are occupied before the two-SSE-slot pair, which
       spills as a unit. The following mixed value may use the last slot. */
    if(air_var(6,0.5L,2.0L,3.0L,4.0L,5.0L,6.0L,2.0,
                  (struct l64_pair){3.0L,4.0L},(struct l64_mixed){5,6.0L})!=533.75L)
        return 38;
    if(air_var(10,L64_ARGS,2.0,(struct l64_pair){3.0L,4.0L},(struct l64_mixed){5,6.0L})!=827.75L)
        return 36;
    return 0;
}
