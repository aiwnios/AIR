#ifndef X87ABI_INTERFACE
#define X87ABI_INTERFACE
typedef long double x87;
typedef x87 (*callback)(int,double,x87);
x87 air_calc(callback,int,double,x87);
int air_ivar(x87);
void air_save(x87,x87 *);
double air_double(x87);
float air_float(x87);
int host_var(unsigned, ...);
/* This order forces padding after the seventh integer, and a second alignment
   boundary after the ninth SSE argument, before the next x87 argument. */
#define MIXARGS int a,int b,int c,int d,int e,int f,int g,x87 x, \
                float h,double i,float j,double k,float l,double m, \
                float n,double o,float p,x87 y,int q
#define MIXVALUES a,b,c,d,e,f,g,x,h,i,j,k,l,m,n,o,p,y,q
x87 air_mix(MIXARGS);
x87 host_mix(MIXARGS);

extern x87 air_static;
x87 air_ops(x87,x87,x87);
unsigned air_cmp(x87,x87);
_Bool air_truth(x87);
unsigned long long air_u64(x87);
long long air_i64(x87);
unsigned char air_uchar(x87);
signed char air_schar(x87);
x87 air_from_u64(unsigned long long);
x87 air_from_i64(long long);
x87 air_from_f32(float);
x87 air_from_f64(double);
x87 air_local(x87);
/* Distinct register and memory classes interleaved with x87 stack arguments. */
typedef struct { double d; long i; } Pair;
typedef struct { long a,b,c; } Triple;
typedef unsigned __int128 U128;
x87 air_compose(Pair,x87,U128,Triple);
x87 host_compose(Pair,x87,U128,Triple);
Pair air_pair(x87,Pair);
Pair host_pair(x87,Pair);
Triple air_triple(Triple,x87,Pair);
Triple host_triple(Triple,x87,Pair);
U128 air_widearg(x87,U128);
U128 host_widearg(x87,U128);
x87 air_va(x87,double,...);
x87 air_va_call(x87);
typedef struct { x87 x[1]; } Box;
typedef union { x87 x; U128 u; } BothGp;
typedef union { x87 x; unsigned long u; } TailX87Up;
typedef union { x87 x; double d; } ConflictSse;
Box air_box(Box);
Box host_box(Box);
BothGp air_both_gp(BothGp);
BothGp host_both_gp(BothGp);
TailX87Up air_tail_x87(TailX87Up);
TailX87Up host_tail_x87(TailX87Up);
ConflictSse air_conflict_sse(ConflictSse);
ConflictSse host_conflict_sse(ConflictSse);
Box air_boxva(int,...);
#endif
