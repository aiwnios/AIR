typedef _Complex float CF;
typedef _Complex double CD;
typedef _Complex long double CL;

double real_float(CF z) { return (double)z; }
float real_narrow(CD z) { return (float)z; }
int real_integer(CD z) { return (int)z; }
unsigned long real_unsigned(CD z) { return (unsigned long)z; }
_Bool both_truth(CD z) { return (_Bool)z; }
long double real_widen(CD z) { return (long double)z; }
double real_ld(CL z) { return (double)z; }
long double real_ld_direct(CL z) { return (long double)z; }
double real_volatile(const volatile CD *z) { return (double)*z; }
_Bool truth_volatile(const volatile CD *z) { return (_Bool)*z; }
double real_evaluation(CD (*z)(void)) { return (double)z(); }

static double constant_simple=(double)__builtin_complex(3.75,17.0);
static int constant_integer=(int)__builtin_complex(-9.75,28.0);
static double constant_rounded=(double)(CF)__builtin_complex(16777217.0,41.0);
double real_constant(void) { return constant_simple+constant_integer+constant_rounded; }
