/* Freestanding cross-target execution test; no target libc or sysroot. */
typedef unsigned long usize;
typedef unsigned int u32;
typedef union { float fl; u32 bits; } F32;
extern double air_frame_and_vars(double,double,double,double,usize);
extern float air_math(float,float);
extern float air_load_store(const float*,float*);
#define FCMP_DECLS(S,T) \
  extern int air_##S##_eq(T,T), air_##S##_ne(T,T), air_##S##_lt(T,T), \
             air_##S##_le(T,T), air_##S##_gt(T,T), air_##S##_ge(T,T)
FCMP_DECLS(f32,float);
FCMP_DECLS(f64,double);

#define CHECK_FCMP(S,T,A,B) \
  do { T a_=(A), b_=(B); \
    if (air_##S##_eq(a_,b_)!=(a_==b_) || air_##S##_ne(a_,b_)!=(a_!=b_) || \
        air_##S##_lt(a_,b_)!=(a_<b_) || air_##S##_le(a_,b_)!=(a_<=b_) || \
        air_##S##_gt(a_,b_)!=(a_>b_) || air_##S##_ge(a_,b_)!=(a_>=b_)) return 3; \
  } while (0)
extern float air_round(double);
extern double air_extend(float);
extern usize air_bits(float);
extern float air_call(usize,float,float);
extern float air_many(float,float,float,float,float,float,float,float,float,float);
extern float air_call_many(usize,float,float,float,float,float,float,float,float,float,float);
extern long air_to_int(float);
extern float air_from_uint(usize);
extern signed char air_i8(signed char,signed char);
extern unsigned char air_u8(unsigned char,unsigned char);
extern short air_i16(short,short);
extern unsigned short air_u16(unsigned short,unsigned short);
extern int air_i32(int,int);
extern unsigned int air_u32(unsigned int,unsigned int);
extern long air_i8_ninth(signed char,signed char,signed char,signed char,signed char,
                         signed char,signed char,signed char,signed char);
extern long air_call_i8(usize,signed char);

static __attribute__((noinline)) float callback(float a,float b) { return a-b; }
static __attribute__((noinline)) long callback_i8(signed char x) { return x-123; }
static __attribute__((noinline)) float many(float a,float b,float c,float d,float e,
                                           float f,float g,float h,float i,float j) {
  return a+b+c+d+e+f+g+h+i+j;
}
static unsigned remaining;
static usize loop_callback(void) { return --remaining; }

static u32 next(u32 *state) {
  *state^=*state<<13; *state^=*state>>17; *state^=*state<<5;
  return *state;
}

int test(void) {
  if (air_math(16777216.0f,1.0f)!=0.0f) return 1;
  if (air_round(16777217.0)!=16777216.0f || air_extend(-0.25f)!=-0.25) return 2;
  F32 nan={.bits=0x7fc01234u}, negative_zero={.bits=0x80000000u};
  const double values[]={-__builtin_inf(),-1.0,-0.0,0.0,1.0,__builtin_inf(),
                         __builtin_nan("17"),-__builtin_nan("18")};
  for (unsigned i=0;i<sizeof values/sizeof values[0];i++)
    for (unsigned j=0;j<sizeof values/sizeof values[0];j++) {
      CHECK_FCMP(f32,float,values[i],values[j]);
      CHECK_FCMP(f64,double,values[i],values[j]);
    }
  if (air_bits(negative_zero.fl)!=negative_zero.bits) return 4;
  if (air_call((usize)callback,1.25f,3.75f)!=-2.5f) return 5;
  if (air_many(1,2,3,4,5,6,7,8,9,10)!=19.0f) return 6;
  struct { float out; u32 sentinel; } out={0,0xdeadbeef};
  float x=17.25f;
  if (air_load_store(&x,&out.out)!=-17.25f || out.out!=-17.25f || out.sentinel!=0xdeadbeef) return 7;
  if (air_to_int(-123.9f)!=-123 || air_to_int(nan.fl)!=0) return 8;
  if (air_from_uint(~0UL)!=(float)~0UL) return 9;
  if (air_call_many((usize)many,1,2,3,4,5,6,7,8,9,10)!=55.0f) return 11;
  if (air_i8(127,1)!=-128 || air_u8(255,2)!=1) return 12;
  if (air_i16(32767,1)!=-32768 || air_u16(65535,2)!=1) return 13;
  if (air_i32(2147483647,1)!=-2147483647-1 || air_u32(0x7fffffffu,2)!=0x80000001u) return 14;
  if (air_i8_ninth(1,2,3,4,5,6,7,8,-128)!=-128 || air_call_i8((usize)callback_i8,-100)!=-223)
    return 15;
  remaining=3;
  if (air_frame_and_vars(40.0,1.0,2.0,3.0,(usize)loop_callback)!=46.0 || remaining) return 17;
  u32 state=0x26ab5311u;
  for (unsigned i=0;i<10000;i++) {
    volatile float a=(float)(int)next(&state)*0.00006f;
    volatile float b=(float)(int)next(&state)*0.00007f;
    volatile float sum=a+b;
    float expected=sum-a;
    if (air_math(a,b)!=expected) return 10;
    u32 aint=next(&state), bint=next(&state);
    if (air_u32(aint,bint)!=aint+bint ||
        (u32)air_i32((int)aint,(int)bint)!=aint+bint ||
        (unsigned char)air_i8((signed char)aint,(signed char)bint)!=(unsigned char)(aint+bint) ||
        (unsigned short)air_i16((short)aint,(short)bint)!=(unsigned short)(aint+bint)) return 16;
  }
  return 0;
}
