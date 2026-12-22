#include "interface.h"
#include <stdarg.h>
x87 air_calc(callback cb,int n,double s,x87 x) { return cb(n,s,x)+0x1p-61L; }
x87 air_mix(MIXARGS) { return host_mix(MIXVALUES) + x-y; }
int air_ivar(x87 x) { return host_var(4,77,x,8.5,x+0x1p-61L); }
void air_save(x87 x,x87 *out) { *out=x; }
double air_double(x87 x) { return (double)x; }
float air_float(x87 x) { return (float)x; }

x87 air_static = 0x1.000000000000001p0L;
x87 air_ops(x87 a,x87 b,x87 c) {
    return -((a-b)*c)/b;
}
unsigned air_cmp(x87 a,x87 b) {
    return (a < b) | ((a <= b) << 1) | ((a == b) << 2) |
           ((a != b) << 3) | ((a >= b) << 4) | ((a > b) << 5);
}
_Bool air_truth(x87 a) { if (a) return 1; return 0; }
unsigned long long air_u64(x87 a) { return (unsigned long long)a; }
long long air_i64(x87 a) { return (long long)a; }
unsigned char air_uchar(x87 a) { return (unsigned char)a; }
signed char air_schar(x87 a) { return (signed char)a; }
x87 air_from_u64(unsigned long long x) { return x; }
x87 air_from_i64(long long x) { return x; }
x87 air_from_f32(float x) { return x; }
x87 air_from_f64(double x) { return x; }
x87 air_local(x87 x) { volatile x87 values[2]={x,air_static}; return values[0]+values[1]; }

x87 air_compose(Pair p,x87 x,U128 w,Triple m) {
    return host_compose(p,x,w,m)+0x1p-61L;
}
Pair air_pair(x87 x,Pair p) {
    Pair q=host_pair(x,p);
    q.i+=9;
    return q;
}
Triple air_triple(Triple t,x87 x,Pair p) {
    Triple q=host_triple(t,x,p);
    q.c+=25;
    return q;
}
U128 air_widearg(x87 x,U128 w) {
    return host_widearg(x,w)+1;
}
x87 air_va(x87 x,double marker,...) {
    va_list list;
    va_start(list,marker);
    unsigned long n=va_arg(list,unsigned long);
    x87 delta=va_arg(list,x87);
    double d=va_arg(list,double);
    va_end(list);
    return x+(x87)n+delta+(d-marker);
}
x87 air_va_call(x87 x) { return air_va(x,0.5,0UL,0x1p-61L,0.5); }

Box air_box(Box b) {
    Box result=host_box(b);
    result.x[0]+=0x1p-61L;
    return result;
}
BothGp air_both_gp(BothGp v) {
    BothGp result=host_both_gp(v);
    result.u+=2;
    return result;
}
TailX87Up air_tail_x87(TailX87Up v) {
    TailX87Up result=host_tail_x87(v);
    result.u+=3;
    return result;
}
ConflictSse air_conflict_sse(ConflictSse v) {
    ConflictSse result=host_conflict_sse(v);
    result.d+=0.25;
    return result;
}

Box air_boxva(int marker,...) {
    va_list list;
    va_start(list,marker);
    Box b=va_arg(list,Box);
    va_end(list);
    return b;
}
