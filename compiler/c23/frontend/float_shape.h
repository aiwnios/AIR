#ifndef AIR_C23_FLOAT_SHAPE_H
#define AIR_C23_FLOAT_SHAPE_H
/* Target SysV binary formats. The exponent is entirely in the high word
   of both larger types. x87's explicit integer bit is not payload. */
typedef struct {
    uint64_t exponent, fraction, low_fraction;
    unsigned offset, word_bits;
} FeFloatShape;
static inline FeFloatShape fe_float_shape(const Type *t) {
    switch(t->bits) {
    case 16:
        if(t->float_family==FE_FLOAT_BF16)return (FeFloatShape){0x7f80,0x7f,0,0,16};
        return (FeFloatShape){0x7c00,0x3ff,0,0,16};
    case 32:return (FeFloatShape){UINT64_C(0x7f800000),UINT64_C(0x7fffff),0,0,32};
    case 64:return (FeFloatShape){UINT64_C(0x7ff0000000000000),UINT64_C(0xfffffffffffff),0,0,64};
    case 80:return (FeFloatShape){0x7fff,0,UINT64_C(0x7fffffffffffffff),8,16};
    case 128:return (FeFloatShape){UINT64_C(0x7fff000000000000),UINT64_C(0xffffffffffff),UINT64_MAX,8,64};
    default:return (FeFloatShape){0};
    }
}
enum { FE_FPNAN, FE_FPINF, FE_FPNORMAL, FE_FPSUBNORMAL, FE_FPZERO, FE_FPCOUNT };
#endif
