_Static_assert(__builtin_types_compatible_p(__typeof__(__builtin_assume_aligned((const int *)0,16)),void *),"return");
_Static_assert(__builtin_llabs(-1234567890123LL)==1234567890123LL,"ice");
_Static_assert(__builtin_isinf(-__builtin_inf())==-1,"negative infinity");
typedef __int128 __int128_t;
typedef unsigned __int128 __uint128_t;
long long q(__uint128_t x){auto __uint128_t a;a=x;return (long long)(a>>64);}
int p; static int step(int n) { p+=n;return n; }
static char buf[]="aabbccdd";
static char *next(int n){p+=n; return buf+1;}
void *align(void){return __builtin_assume_aligned(next(1),step(16),step(1));}
int mem(void){return __builtin_memchr(buf,'b',8)==buf+2&&__builtin_memchr(buf,'b',1)==0
  &&__builtin_memrchr(buf,'b',8)==buf+3&&__builtin_rawmemchr(buf,'b')==buf+2;}
long long z(long long x){return __builtin_llabs(x);}
double d(double x){return __builtin_fabs(x);}
long double l(long double x){return __builtin_fabsl(x);}
int i(double v){return __builtin_isinf(v);}
int j(float v){return __builtin_isinf_sign(v);}
int k(long double v){return __builtin_isinf_sign(v);}
double mathlog10(double x){return __builtin_log10(x);}
double mathlog2(double x){return __builtin_log2(x);}
long double mathlogl(long double x){return __builtin_logl(x);}
float mathnext(float x,float y){return __builtin_nextafterf(x,y);}
