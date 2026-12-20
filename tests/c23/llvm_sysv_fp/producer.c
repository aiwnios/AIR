typedef double (*Cpu)(signed char, unsigned short, long, long, long, long, long,
                      float, double, double, double, double, double, double, double, float);
extern double host_mix(signed char, unsigned short, long, long, long, long, long,
                       float, double, double, double, double, double, double, double, float);
extern float host_f32(float);
extern double host_address(double);

double air_fp_mix(signed char a, unsigned short b, long c, long d, long e, long f, long g,
                  float x0, double x1, double x2, double x3, double x4, double x5, double x6,
                  double x7, float x8) {
  return a + 3.0*b + 5.0*c + 7.0*d + 11.0*e + 13.0*f + 17.0*g +
         19.0*x0 + 23.0*x1 + 29.0*x2 + 31.0*x3 + 37.0*x4 + 41.0*x5 +
         43.0*x6 + 47.0*x7 + 53.0*x8;
}
double air_fp_call(Cpu f, long k) {
  return f(-111,65501,k,4,5,6,7,0.5f,-1.25,2.0,3.0,4.0,5.0,6.0,7.0,-8.25f);
}
double air_fp_direct(long k) {
  return host_mix(-111,65501,k,4,5,6,7,0.5f,-1.25,2.0,3.0,4.0,5.0,6.0,7.0,-8.25f);
}
float air_fp_direct32(float f) { return host_f32(f); }
double (*air_fp_addr(void))(double) { return host_address; }
double (*air_fp_slot)(double)=host_address;

float air_fp_neg32(float x) { return -x; }
double air_fp_id64(double x) { return x; }
double air_fp_neg64(double x) { return -x; }
float air_fp_literal32(unsigned x) { return x ? -0.0f : 0x1p-149f; }
double air_fp_literal64(unsigned x) { return x ? -0.0 : 0x1p-1074; }
float air_fp_global32=-0.0f;
static double air_fp_global64=0x1.fffffffffffffp+3;
double air_fp_read_global(void) { return air_fp_global64; }

unsigned air_fp_compare(double x, double y) {
  return (x==y) | ((x!=y)<<1) | ((x<y)<<2) | ((x<=y)<<3) |
         ((x>y)<<4) | ((x>=y)<<5) | ((_Bool)x<<6) | ((x?1:0)<<7);
}
float air_fp_mem(volatile float *p, float x, double scale) {
  *p=x;
  return (*p + (float)scale) * (float)scale - (float)scale;
}
double air_fp_arith(double a, double b, double c) { return (a+b)*c - a/b; }
long air_fp_i64(double x) { return (long)x; }
unsigned long air_fp_u64(double x) { return (unsigned long)x; }
double air_fp_from_i64(long x) { return (double)x; }
double air_fp_from_u64(unsigned long x) { return (double)x; }
float air_fp_narrow(double x) { return (float)x; }
double air_fp_widen(float x) { return (double)x; }
