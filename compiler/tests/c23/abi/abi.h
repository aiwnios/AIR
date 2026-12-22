#ifndef C23_ABI_FIXTURES_H
#define C23_ABI_FIXTURES_H
/* Select one independent case per compilation. No LTO: exercise the linker ABI. */
#if CASE == 1
struct mixed { double d; int i; };
struct mixed go(struct mixed, int);
#elif CASE == 2
struct large { long a[3]; };
struct large go(struct large, long, struct large);
#elif CASE == 3
double go(unsigned n, ...);
#elif CASE == 4
double go(int,int,int,int,int,int,int,int,double,double,double,double,double,double,double,double,double,double);
#elif CASE == 5
signed char go(signed char, unsigned short, _Bool);
#elif CASE == 6
typedef double (*func)(int, double);
double go(func, int);
#elif CASE == 7
extern _Thread_local int tls_var;
int *go(int);
#elif CASE == 8
typedef unsigned _BitInt(67) bigbits;
bigbits go(bigbits, unsigned);
#elif CASE == 9
long double go(long double, long double);
#elif CASE == 10
union word { double d; unsigned long u; };
struct sse_pair { float a,b,c,d; };
struct sse_pair go(union word,struct sse_pair);
#elif CASE == 11
typedef long (*cb9)(long,long,long,long,long,long,long,long,long);
long go(cb9,long,long,long,long,long,long,long,long,long);
#elif CASE == 12
long go(long,long,long,long,long,long,...);
#elif CASE == 13
long go(long,long,long,long,long,long,long,long,long,...);
#elif CASE == 14
long go(double,double,double,double,double,double,double,double,double,long,...);
#elif CASE == 15
long go(long,double,long,double,long,double,long,double,long,double,long,double,
        long,double,long,double,long,double,long,double,...);
#elif CASE == 16
struct result { double a,b,c; };
struct result go(float,float,float,float,float,float,float,float,float,...);
#elif CASE == 17 || CASE == 18
struct mixed_arg { double d; long l; };
#if CASE == 17
double go(long,long,long,long,long,long,struct mixed_arg,double);
#else
long go(double,double,double,double,double,double,double,double,struct mixed_arg,long);
#endif
#elif CASE == 19
struct arg_pair { long a,b; };
int go(long,long,long,long,long,...);
#elif CASE == 20
struct arg_pair { double a,b; };
int go(double,double,double,double,double,double,double,...);
#elif CASE == 21 || CASE == 22
struct arg_pair { long l; double d; };
#if CASE == 21
int go(long,long,long,long,long,double,double,double,double,double,double,double,double,...);
#else
int go(long,long,long,long,long,long,double,double,double,double,double,double,double,...);
#endif
#else
#error unknown case
#endif
#endif
