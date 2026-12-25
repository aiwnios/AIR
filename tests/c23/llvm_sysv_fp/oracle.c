#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef double (*Cpu)(signed char, unsigned short, long, long, long, long, long,
                      float, double, double, double, double, double, double, double, float);
double air_fp_mix(signed char, unsigned short, long, long, long, long, long,
                  float, double, double, double, double, double, double, double, float);
double air_fp_call(Cpu, long);
double air_fp_direct(long);
float air_fp_direct32(float);
double (*air_fp_addr(void))(double);
extern double (*air_fp_slot)(double);
extern float air_fp_global32;
double air_fp_read_global(void);
float air_fp_neg32(float);
double air_fp_id64(double);
double air_fp_neg64(double);
float air_fp_literal32(unsigned);
double air_fp_literal64(unsigned);
unsigned air_fp_compare(double,double);
float air_fp_mem(volatile float *,float,double);
double air_fp_arith(double,double,double);
long air_fp_i64(double);
unsigned long air_fp_u64(double);
double air_fp_from_i64(long);
double air_fp_from_u64(unsigned long);
float air_fp_narrow(double);
double air_fp_widen(float);

double host_mix(signed char a,unsigned short b,long c,long d,long e,long f,long g,
                float x0,double x1,double x2,double x3,double x4,double x5,double x6,
                double x7,float x8) {
  return a + 3.0*b + 5.0*c + 7.0*d + 11.0*e + 13.0*f + 17.0*g +
         19.0*x0 + 23.0*x1 + 29.0*x2 + 31.0*x3 + 37.0*x4 + 41.0*x5 +
         43.0*x6 + 47.0*x7 + 53.0*x8;
}
float host_f32(float x) { return x*2.0f; }
double host_address(double x) { return x+0.25; }

static unsigned host_compare(double x,double y) {
  return (x==y) | ((x!=y)<<1) | ((x<y)<<2) | ((x<=y)<<3) |
         ((x>y)<<4) | ((x>=y)<<5) | ((_Bool)x<<6) | ((x?1:0)<<7);
}
static uint32_t fbits(float f) {uint32_t u; memcpy(&u,&f,4); return u;}
static uint64_t dbits(double f) {uint64_t u; memcpy(&u,&f,8); return u;}
static double dfrom(uint64_t u) {double f; memcpy(&f,&u,8); return f;}
#define CHECK(x) do { if(!(x)) {fprintf(stderr,"failed at %d: %s\n",__LINE__,#x);return 1;} } while(0)
int main(void) {
  for (int k=-128;k<128;k++) {
    double want=host_mix(-111,65501,k,4,5,6,7,0.5f,-1.25,2.0,3.0,4.0,5.0,6.0,7.0,-8.25f);
    CHECK(air_fp_call(host_mix,k)==want);
    CHECK(air_fp_call(air_fp_mix,k)==want);
    CHECK(air_fp_direct(k)==want);
    CHECK(air_fp_mix(-111,65501,k,4,5,6,7,0.5f,-1.25,2.0,3.0,4.0,5.0,6.0,7.0,-8.25f)==want);
  }
  CHECK(air_fp_direct32(3.125f)==6.25f);
  CHECK(air_fp_addr()==host_address && air_fp_slot==host_address);
  CHECK(air_fp_addr()(2.5)==2.75 && air_fp_slot(-2.5)==-2.25);
  double values[] = {0.0,-0.0,-3.0,9.0,0x1p-1074,0x1.fffffffffffffp+1023,
                    dfrom(UINT64_C(0x7ff0000000000000)),dfrom(UINT64_C(0xfff0000000000000)),
                    dfrom(UINT64_C(0x7ff80000000abcde)),dfrom(UINT64_C(0xfff8000000004321))};
  for (unsigned i=0;i<sizeof(values)/sizeof(*values);i++) {
    CHECK(dbits(air_fp_id64(values[i]))==dbits(values[i]));
    CHECK(dbits(air_fp_neg64(values[i]))==(dbits(values[i])^UINT64_C(0x8000000000000000)));
    for (unsigned j=0;j<sizeof(values)/sizeof(*values);j++)
      CHECK(air_fp_compare(values[i],values[j])==host_compare(values[i],values[j]));
  }
  CHECK(fbits(air_fp_neg32(0.0f))==UINT32_C(0x80000000));
  CHECK(fbits(air_fp_neg32(-0.0f))==0);
  CHECK(fbits(air_fp_literal32(0))==1 && fbits(air_fp_literal32(1))==UINT32_C(0x80000000));
  CHECK(dbits(air_fp_literal64(0))==1 && dbits(air_fp_literal64(1))==UINT64_C(0x8000000000000000));
  CHECK(fbits(air_fp_global32)==UINT32_C(0x80000000));
  CHECK(air_fp_read_global()==0x1.fffffffffffffp+3);
  volatile float mem;
  CHECK(air_fp_mem(&mem,3.5f,4.0)==26.0f && mem==3.5f);
  CHECK(air_fp_arith(8,4,3)==34);
  CHECK(air_fp_i64(-30000000005.75)==-30000000005L);
  CHECK(air_fp_u64(0x1.0000000000001p63)==UINT64_C(0x8000000000000800));
  /* C permits these conversions: integer truncation lies in the target
     range, including -0.75 -> 0 for unsigned. Do not execute NaN/Inf or
     out-of-range float-to-int conversions (undefined by C). */
  const double si[] = {-0x1p63, -0x1.fffffffffffffp62, -0.75, -0.0, 0.0,
                       0.75, 0x1.fffffffffffffp62};
  const double ui[] = {-0.75, -0.0, 0.0, 0.75, 0x1p63,
                       0x1.fffffffffffffp63};
  for(unsigned i=0;i<sizeof(si)/sizeof(*si);i++)CHECK(air_fp_i64(si[i])==(long)si[i]);
  for(unsigned i=0;i<sizeof(ui)/sizeof(*ui);i++)CHECK(air_fp_u64(ui[i])==(unsigned long)ui[i]);
  CHECK(air_fp_from_i64(-1234567890123456L)==-1234567890123456.0);
  CHECK(air_fp_from_u64(UINT64_C(0x8000000000000800))==0x1.0000000000001p63);
  CHECK(air_fp_narrow(0x1.000001p0)==1.0f);
  CHECK(air_fp_widen(0x1.000002p0f)==0x1.000002p0);
  puts("LLVM floating-point SysV ABI and codegen passed");
}
