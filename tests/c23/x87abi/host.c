#include <stdarg.h>
#include <math.h>
#include <limits.h>
#include "interface.h"
x87 host_mix(MIXARGS) {
    return a+2*b+3*c+4*d+5*e+6*f+7*g+8*x+9*h+10*i+11*j+
           12*k+13*l+14*m+15*n+16*o+17*p+18*y+19*q;
}
static x87 cb(int n,double s,x87 x) { return n+s+x; }
int host_var(unsigned n,...) {
    va_list ap; va_start(ap,n);
    int ok=va_arg(ap,int)==77 && va_arg(ap,x87)==1+0x1p-60L &&
           va_arg(ap,double)==8.5 && va_arg(ap,x87)==1+0x1p-60L+0x1p-61L;
    va_end(ap); return ok;
}

x87 host_compose(Pair p,x87 x,U128 w,Triple m) {
    return p.d+p.i+x+(unsigned long)w+(unsigned long)(w >> 64)+m.a+2*m.b+3*m.c;
}
Pair host_pair(x87 x,Pair p) { return (Pair){p.d+(double)x,p.i+(long)x}; }
Triple host_triple(Triple t,x87 x,Pair p) { return (Triple){t.a+p.i,t.b+(long)x,t.c+(long)p.d}; }
U128 host_widearg(x87 x,U128 w) { return w+(unsigned long)x; }

Box host_box(Box b) { b.x[0]+=0x1p-61L; return b; }
BothGp host_both_gp(BothGp v) { v.u+=(U128)1 << 64; return v; }
TailX87Up host_tail_x87(TailX87Up v) { v.u+=1; return v; }
ConflictSse host_conflict_sse(ConflictSse v) { v.d+=0.5; return v; }

int main(void) {
    x87 x=1+0x1p-60L, y;
    if (air_calc(cb,1,-1.0,x)!=x+0x1p-61L) return 1;
    if (!air_ivar(x)) return 2;
    air_save(x,&y); if (y!=x) return 3;
    if (air_float(1.25L)!=1.25f || air_double(-2.75L)!=-2.75) return 4;
    x87 expected=host_mix(1,2,3,4,5,6,7,0.5L,9,10,11,12,13,14,15,16,17,-0.25L,19)+0.75L;
    if (air_mix(1,2,3,4,5,6,7,0.5L,9,10,11,12,13,14,15,16,17,-0.25L,19)!=expected) return 5;
    if (air_static != 0x1.000000000000001p0L || air_local(x) != x+air_static) return 6;
    if (air_truth(0.0L) || air_truth(-0.0L) || !air_truth(0x1p-16440L) ||
        !air_truth((x87)NAN)) return 7;
    if (air_cmp(-1.0L, 3.0L) != 11 || air_cmp(3.0L, -1.0L) != 56 ||
        air_cmp(x,x) != 22 || air_cmp(NAN,3) != 8 || air_cmp(3,NAN) != 8) return 8;
    if (air_u64(0x1p63L) != (1ULL << 63) ||
        air_u64(0x1.fffffffffffffffep63L) != ULLONG_MAX ||
        air_i64(-0x1p63L) != LLONG_MIN || air_i64(-1.99L) != -1 ||
        air_uchar(255.99L) != 255 || air_schar(-128.99L) != -128) return 9;
    if (air_from_u64(ULLONG_MAX) != (x87)ULLONG_MAX ||
        air_from_u64((1ULL << 63) + 1) != 0x1.0000000000000002p63L ||
        air_from_i64(LLONG_MIN) != -0x1p63L ||
        air_from_f32(3.14f) != (x87)3.14f || air_from_f64(3.14) != (x87)3.14) return 10;
    for (unsigned i=1;i<=20000;i++) {
        x87 a=(x87)i/0x1.71828p0L;
        x87 b=0x1p-3971L + (x87)(20001-i)/97.0L;
        x87 c=0.1L*(x87)i;
        if (air_ops(a,b,c)!=-((a-b)*c)/b) return 11;
        if (air_u64((x87)i+0.875L) != i) return 12;
    }
    Pair p={-3.5,4}; Triple t={1,2,-1}; U128 w=((U128)1 << 100)+4;
    x87 residual=0x1p-60L;
    if (air_compose(p,residual,(U128)0,t)!=host_compose(p,residual,(U128)0,t)+0x1p-61L) return 13;
    if (air_compose(p,residual,w,t)!=host_compose(p,residual,w,t)+0x1p-61L) return 14;
    Pair pr=air_pair(2.0L,p);
    if (pr.d!=-1.5 || pr.i!=15) return 15;
    Triple tr=air_triple(t,2.0L,p);
    if (tr.a!=5 || tr.b!=4 || tr.c!=21) return 16;
    if (air_widearg(2,w)!=w+3) return 17;
    if (air_va(x,0.5,0UL,0x1p-61L,0.5)!=x+0x1p-61L ||
        air_va_call(x)!=x+0x1p-61L ||
        air_va(12.25L,0.5,3UL,1.25L,0.75)!=16.75L) return 18;
    if (air_box((Box){{x}}).x[0]!=x+0x1p-60L) return 19;
    if (air_both_gp((BothGp){.u=w}).u!=w+((U128)1 << 64)+2) return 20;
    if (air_tail_x87((TailX87Up){.u=0xfedcba9876543210UL}).u!=0xfedcba9876543214UL) return 21;
    if (air_conflict_sse((ConflictSse){.d=3.0}).d!=3.75) return 22;
    if (air_boxva(0,(Box){{-x}}).x[0]!=-x) return 23;
    return 0;
}
