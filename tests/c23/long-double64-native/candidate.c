#include "abi.h"
#include <float.h>
#include <stddef.h>

#if !defined(__LONG_DOUBLE_64__) || __SIZEOF_LONG_DOUBLE__ != 8 || \
    __LDBL_MANT_DIG__ != 53 || LDBL_DIG != 15 || LDBL_MAX_EXP != 1024 || \
    LDBL_MIN_EXP != (-1021) || LDBL_DECIMAL_DIG != 17 || DECIMAL_DIG != 17
#error inconsistent binary64 long double predefines
#endif
_Static_assert(sizeof(long double)==8 && _Alignof(long double)==8);
_Static_assert(sizeof(l64_complex)==16 && _Alignof(l64_complex)==8);
_Static_assert(sizeof(struct l64_pair)==16 && sizeof(struct l64_mixed)==16);
_Static_assert(offsetof(struct l64_mixed,x)==8);
_Static_assert(sizeof(_Float64x)==16);
_Static_assert(!__builtin_types_compatible_p(double,long double));
_Static_assert(!__builtin_types_compatible_p(double _Complex,l64_complex));
_Static_assert(_Generic(1.0L,long double:1,default:0));
_Static_assert(_Generic(1.0+(long double)2,long double:1,default:0));
_Static_assert(_Generic((long double)2+1.0,long double:1,default:0));
_Static_assert(_Generic(1.0L+1.0f64,_Float64:1,default:0));
_Static_assert(_Generic(1.0f32x+1.0L,long double:1,default:0));
_Static_assert(_Generic(__builtin_infl(),long double:1,default:0));
_Static_assert(_Generic(__builtin_nanl("1"),long double:1,default:0));
_Static_assert(_Generic(LDBL_EPSILON,long double:1,default:0));
_Static_assert(_Generic(__builtin_creall(1.0Li),long double:1,default:0));

#define L64_PREFIX air
#include "operations.inc"

#define L64_ARGS 0.5L,2.0L,3.0L,4.0L,5.0L,6.0L,7.0L,8.0L,9.0L,10.0L
static const long double literal=0x1.00000000000008p0L;  /* exactly halfway, ties to even */
static const long double epsilon=LDBL_EPSILON;
int air_check_host(void) {
    if(literal!=1.0L || epsilon!=0x1p-52L || LDBL_MAX!=DBL_MAX ||
       LDBL_MIN!=DBL_MIN || LDBL_TRUE_MIN!=DBL_TRUE_MIN)return 1;
    if(host_direct(1.25f,2.0,3.25L)!=7.75L)return 2;
    struct l64_pair p=host_pair((struct l64_pair){1.5L,2.5L},(struct l64_mixed){4,3.5L});
    if(p.x!=5.5L||p.y!=6.0L)return 3;
    struct l64_mixed m=host_mixed((struct l64_mixed){6,7.125L});
    if(m.tag!=8||m.x!=7.0L)return 4;
    struct l64_large box=host_large((struct l64_large){{1.0L,2.0L,3.0L}});
    if(box.x[2]!=6.0L)return 5;
    l64_complex c=host_complex(__builtin_complex(4.0L,5.0L));
    if(__builtin_creall(c)!=6.0L||__builtin_cimagl(c)!=2.0L)return 6;
    if(host_var(2,0.5L,2.0L,2.0,(struct l64_pair){3.0L,4.0L},(struct l64_mixed){5,6.0L})!=447.75L)
        return 37;
    /* Seven SSE slots are occupied before the two-SSE-slot pair, which
       spills as a unit. The following mixed value may use the last slot. */
    if(host_var(6,0.5L,2.0L,3.0L,4.0L,5.0L,6.0L,2.0,
                  (struct l64_pair){3.0L,4.0L},(struct l64_mixed){5,6.0L})!=533.75L)
        return 38;
    if(host_var(10,L64_ARGS,2.0,(struct l64_pair){3.0L,4.0L},(struct l64_mixed){5,6.0L})!=827.75L)
        return 7;
    return 0;
}
