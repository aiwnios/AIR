/* Freestanding cross-target execution test; no target libc or sysroot. */
typedef unsigned long usize;
typedef unsigned int u32;
typedef union { float fl; u32 bits; } F32;
extern float air_math(float,float);
extern float air_load_store(const float*,float*);
extern int air_ordered_lt(float,float);
extern float air_round(double);
extern double air_extend(float);
extern usize air_bits(float);
extern float air_call(usize,float,float);
extern float air_many(float,float,float,float,float,float,float,float,float,float);
extern float air_call_many(usize,float,float,float,float,float,float,float,float,float,float);
extern long air_to_int(float);
extern float air_from_uint(usize);

static __attribute__((noinline)) float callback(float a,float b) { return a-b; }
static __attribute__((noinline)) float many(float a,float b,float c,float d,float e,
                                           float f,float g,float h,float i,float j) {
  return a+b+c+d+e+f+g+h+i+j;
}
static u32 next(u32 *state) {
  *state^=*state<<13; *state^=*state>>17; *state^=*state<<5;
  return *state;
}

int test(void) {
  if (air_math(16777216.0f,1.0f)!=0.0f) return 1;
  if (air_round(16777217.0)!=16777216.0f || air_extend(-0.25f)!=-0.25) return 2;
  F32 nan={.bits=0x7fc01234u}, negative_zero={.bits=0x80000000u};
  if (air_ordered_lt(nan.fl,1.0f) || !air_ordered_lt(-1.0f,2.0f)) return 3;
  if (air_bits(negative_zero.fl)!=negative_zero.bits) return 4;
  if (air_call((usize)callback,1.25f,3.75f)!=-2.5f) return 5;
  if (air_many(1,2,3,4,5,6,7,8,9,10)!=19.0f) return 6;
  struct { float out; u32 sentinel; } out={0,0xdeadbeef};
  float x=17.25f;
  if (air_load_store(&x,&out.out)!=-17.25f || out.out!=-17.25f || out.sentinel!=0xdeadbeef) return 7;
  if (air_to_int(-123.9f)!=-123 || air_to_int(nan.fl)!=0) return 8;
  if (air_from_uint(~0UL)!=(float)~0UL) return 9;
  if (air_call_many((usize)many,1,2,3,4,5,6,7,8,9,10)!=55.0f) return 11;
  u32 state=0x26ab5311u;
  for (unsigned i=0;i<10000;i++) {
    volatile float a=(float)(int)next(&state)*0.00006f;
    volatile float b=(float)(int)next(&state)*0.00007f;
    volatile float sum=a+b;
    float expected=sum-a;
    if (air_math(a,b)!=expected) return 10;
  }
  return 0;
}
