#include "fixture.h"
#include <stdarg.h>

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define CHECK_GP(v,a,b) CHECK((v).first==(a) && (v).second==(b))
#define CHECK_FP(v,a,b) CHECK((v).first==(a) && (v).second==(b))

/* Each distinct value checks which bank was used, not just how many bytes
   the final cursor advanced. The two exhausted cases contain a trailing
   scalar in the nonexhausted bank that must retain the skipped register. */
static int verify_arguments(unsigned mode, va_list *ap) {
    switch (mode) {
    case ALL_REGS: {
        OneGP sg = va_arg(*ap, OneGP);
        OneSSE sf = va_arg(*ap, OneSSE);
        TwoGP dg = va_arg(*ap, TwoGP);
        TwoSSE df = va_arg(*ap, TwoSSE);
        GpSse gf = va_arg(*ap, GpSse);
        SseGp fg = va_arg(*ap, SseGp);
        CHECK_GP(sg, 71u, 113u);
        CHECK_FP(sf, -1.25f, 6.5f);
        CHECK_GP(dg, 0x1122334455667788UL, 0xfedcba9876543210UL);
        CHECK_FP(df, -2.25, 13.125);
        CHECK(gf.i==1234567812345678UL && gf.d==-15.5);
        CHECK(fg.d==31.25 && fg.i==1233454321234321UL);
        CHECK(va_arg(*ap, int)==-80);
        CHECK(va_arg(*ap, double)==0.875);
        break;
    }
    case GP_ROLLBACK: {
        for (int i=1; i<=4; ++i) CHECK(va_arg(*ap, int)==i);
        TwoGP v = va_arg(*ap, TwoGP);
        CHECK_GP(v, 191919191919191UL, 0xfed4321fed4321UL);
        CHECK(va_arg(*ap, int)==55);
        CHECK(va_arg(*ap, double)==0.625);
        break;
    }
    case SSE_ROLLBACK: {
        for (int i=1; i<=7; ++i) CHECK(va_arg(*ap, double)==(double)i);
        TwoSSE v = va_arg(*ap, TwoSSE);
        CHECK_FP(v, 12.25, -0.75);
        CHECK(va_arg(*ap, double)==27.25);
        CHECK(va_arg(*ap, int)==-97);
        break;
    }
    case MIX_GP_EXHAUSTED: {
        for (int i=1; i<=5; ++i) CHECK(va_arg(*ap, int)==i);
        GpSse a = va_arg(*ap, GpSse);
        CHECK(va_arg(*ap, double)==4.625);
        SseGp b = va_arg(*ap, SseGp);
        CHECK(va_arg(*ap, double)==-9.75);
        CHECK(a.i==677777676767676UL && a.d==16.25);
        CHECK(b.d==-12.875 && b.i==81888181888181UL);
        break;
    }
    case MIX_SSE_EXHAUSTED: {
        for (int i=1; i<=8; ++i) CHECK(va_arg(*ap, double)==(double)i);
        GpSse a = va_arg(*ap, GpSse);
        CHECK(va_arg(*ap, int)==-37);
        SseGp b = va_arg(*ap, SseGp);
        CHECK(va_arg(*ap, int)==19);
        CHECK(a.i==9898989898UL && a.d==4.5);
        CHECK(b.d==-2.875 && b.i==122272727UL);
        break;
    }
    case MEMORY_STACK: {
        Memory a = va_arg(*ap, Memory);
        Aligned b = va_arg(*ap, Aligned);
        Packed c = va_arg(*ap, Packed);
        CHECK(a.first==1 && a.second==123456789012UL && a.third==77);
        CHECK(b.d==16.625 && b.i==819819819819UL && b.j==0x8080808080808080UL);
        CHECK(c.ch==197 && c.d==-3.25);
        CHECK(va_arg(*ap, int)==-91);
        CHECK(va_arg(*ap, double)==0.25);
        break;
    }
    case ODD_REGISTER: {
        for (int i=1; i<=4; ++i) CHECK(va_arg(*ap, int)==i);
        Odd v = va_arg(*ap, Odd);
        CHECK_GP(v, 0x7e, 0xdb);
        CHECK(v.third==0xa5);
        CHECK(va_arg(*ap, int)==-55);
        break;
    }
    case ODD_OVERFLOW: {
        for (int i=1; i<=4; ++i) CHECK(va_arg(*ap, int)==i);
        PaddingLane a = va_arg(*ap, PaddingLane);
        Odd v = va_arg(*ap, Odd);
        CHECK(a.tag==710034 && v.first==0x7e && v.second==0xdb && v.third==0xa5);
        CHECK(va_arg(*ap, int)==-57);
        break;
    }
    default:
        return __LINE__;
    }
    return 0;
}

int COLLECT(unsigned mode, ...) {
    va_list ap, copy;
    va_start(ap, mode);
    va_copy(copy, ap);
    int status1 = verify_arguments(mode, &ap);
    int status2 = verify_arguments(mode, &copy);
    va_end(copy);
    va_end(ap);
    return status1 ? status1 : status2;
}

/* Instantiate both a genuine direct call and an indirect call site.
   No fixed-prototype parameter or return has an aggregate type. */
#define CALL_ARGS(...) (alternate ? alternate(__VA_ARGS__) : OTHER_COLLECT(__VA_ARGS__))
int SEND(unsigned mode, dispatch alternate) {
    switch (mode) {
    case ALL_REGS:
        return CALL_ARGS(mode, ((OneGP){71u,113u}), ((OneSSE){-1.25f,6.5f}),
                         ((TwoGP){0x1122334455667788UL,0xfedcba9876543210UL}),
                         ((TwoSSE){-2.25,13.125}), ((GpSse){1234567812345678UL,-15.5}),
                         ((SseGp){31.25,1233454321234321UL}), -80, 0.875);
    case GP_ROLLBACK:
        return CALL_ARGS(mode, 1,2,3,4, ((TwoGP){191919191919191UL,0xfed4321fed4321UL}), 55, 0.625);
    case SSE_ROLLBACK:
        return CALL_ARGS(mode, 1.,2.,3.,4.,5.,6.,7., ((TwoSSE){12.25,-0.75}), 27.25, -97);
    case MIX_GP_EXHAUSTED:
        return CALL_ARGS(mode, 1,2,3,4,5, ((GpSse){677777676767676UL,16.25}), 4.625,
                         ((SseGp){-12.875,81888181888181UL}), -9.75);
    case MIX_SSE_EXHAUSTED:
        return CALL_ARGS(mode, 1.,2.,3.,4.,5.,6.,7.,8., ((GpSse){9898989898UL,4.5}), -37,
                         ((SseGp){-2.875,122272727UL}), 19);
    case MEMORY_STACK:
        return CALL_ARGS(mode, ((Memory){1,123456789012UL,77}),
                         ((Aligned){16.625,819819819819UL,0x8080808080808080UL}),
                         ((Packed){197,-3.25}), -91, 0.25);
    case ODD_REGISTER:
        return CALL_ARGS(mode, 1,2,3,4, ((Odd){0x7e,0xdb,0xa5}), -55);
    case ODD_OVERFLOW:
        return CALL_ARGS(mode, 1,2,3,4, ((PaddingLane){710034}), ((Odd){0x7e,0xdb,0xa5}), -57);
    default:
        return __LINE__;
    }
}
