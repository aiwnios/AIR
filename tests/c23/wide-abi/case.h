typedef unsigned _BitInt(65) u65;
typedef signed _BitInt(97) i97;
typedef unsigned _BitInt(128) u128;

u65 pair65(u65 value, unsigned long add);
i97 signed97(i97 value, unsigned int divisor);
u128 just_fits(unsigned long a, unsigned long b, unsigned long c,
                u128 x, unsigned long d, u128 y);
u128 spills_pair(unsigned long a, unsigned long b, unsigned long c,
                   unsigned long d, unsigned long e, u128 x, unsigned long f);
u128 spills_both(unsigned long a, unsigned long b, unsigned long c,
                   unsigned long d, unsigned long e, unsigned long f,
                   unsigned long before, u128 x, unsigned long after);
u128 interleave_fp(double a, unsigned long b, u128 x, double c, i97 y, float d);
u65 callback65(u65 (*func)(u65,unsigned long), u65 value, unsigned long add);
