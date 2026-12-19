typedef _Complex float CF;
typedef _Complex double CD;
typedef _Complex long double CL;
extern double real_float(CF);
extern float real_narrow(CD);
extern int real_integer(CD);
extern unsigned long real_unsigned(CD);
extern _Bool both_truth(CD);
extern long double real_widen(CD);
extern double real_ld(CL);
extern long double real_ld_direct(CL);
extern double real_volatile(const volatile CD *);
extern _Bool truth_volatile(const volatile CD *);
extern double real_evaluation(CD (*)(void));
extern double real_constant(void);
static int calls;
static CD supply(void) { ++calls; return __builtin_complex(4.5,-301.0); }
int main(void) {
  volatile CD volatile_real=__builtin_complex(-0.0,36.0);
  if (real_float(__builtin_complex(4.5f,-27.0f))!=4.5) return 1;
  if (real_narrow(__builtin_complex(16777217.0,0.0))!=16777216.0f) return 2;
  if (real_integer(__builtin_complex(-3.75,__builtin_inf()))!=-3) return 3;
  if (real_unsigned(__builtin_complex(-0.75,__builtin_nan("7")))!=0UL) return 4;
  if (real_unsigned(__builtin_complex(0x1.0000000000002p63,-1.0))!=0x8000000000001000UL) return 5;
  if (!both_truth(__builtin_complex(0.0,2.0)) || both_truth(__builtin_complex(-0.0,0.0))) return 6;
  if (!__builtin_signbit(real_volatile(&volatile_real)) || !truth_volatile(&volatile_real)) return 7;
  if (real_evaluation(supply)!=4.5 || calls!=1) return 8;
  if (real_ld(__builtin_complex(1.25L,71.0L))!=1.25 || real_widen(__builtin_complex(3.0,5.0))!=3.0L) return 9;
  if (real_ld_direct(__builtin_complex(91.25L,-5.0L))!=91.25L) return 10;
  if (real_constant()!=16777210.75) return 11;
  return 0;
}
