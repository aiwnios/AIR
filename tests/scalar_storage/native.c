#include <stddef.h>
#include <stdint.h>

int puts(const char *);
#define NOINLINE __attribute__((noinline))
#define CHECK(expr) do { if(!(expr))return __LINE__; } while(0)
#define WIDTH(T,suffix,carrier) \
  static NOINLINE carrier read_##suffix(T *p) { return p[-1]; } \
  static NOINLINE void write_##suffix(T *p,T n) { p[1]=n; }
WIDTH(int8_t,s8,int64_t)
WIDTH(uint8_t,u8,uint64_t)
WIDTH(int16_t,s16,int64_t)
WIDTH(uint16_t,u16,uint64_t)
WIDTH(int32_t,s32,int64_t)
WIDTH(uint32_t,u32,uint64_t)
WIDTH(int64_t,s64,int64_t)
WIDTH(uint64_t,u64,uint64_t)

#define EXTEND(T,suffix,carrier) \
  static NOINLINE carrier extend_##suffix(uint64_t x) { T word=x; return word; }
EXTEND(int8_t,s8,int64_t)
EXTEND(uint8_t,u8,uint64_t)
EXTEND(int16_t,s16,int64_t)
EXTEND(uint16_t,u16,uint64_t)
EXTEND(int32_t,s32,int64_t)
EXTEND(uint32_t,u32,uint64_t)

#define TEST(T,suffix,v,w) do { \
  T a[4]={(T)(v),13,42,71}; \
  CHECK(read_##suffix(&a[1])==(v)); \
  write_##suffix(&a[1],(w)); \
  CHECK(a[0]==(v)&&a[1]==13&&a[2]==(w)&&a[3]==71); \
} while(0)

struct Layout { uint8_t before; int16_t signed_word; uint32_t unsigned_word; };
_Static_assert(offsetof(struct Layout,signed_word)==2,"word offset");
_Static_assert(offsetof(struct Layout,unsigned_word)==4,"dword offset");
_Static_assert(sizeof(struct Layout)==8 && _Alignof(struct Layout)==4,"record extent");
static NOINLINE int64_t access_member(struct Layout *a){
  a->signed_word=-130;
  return a->unsigned_word+a->signed_word;
}

struct Bits { unsigned left:3; signed right:5; };
static NOINLINE struct Bits other_storage(struct Bits b) {
  b.right-=2;
  return b;
}
static NOINLINE long narrow(const signed _BitInt(9) *p) { return *p; }
static NOINLINE long observed(volatile const long *p) { return *p; }
static NOINLINE int64_t *get_pointer(int64_t *const *p){return *p;}

static unsigned truth_effects;
static NOINLINE int truth_effect(void) { ++truth_effects; return 7; }
static NOINLINE _Bool truth_f32(float x) { return (_Bool)x; }
static NOINLINE _Bool truth_f64(double x) { return (_Bool)x; }
static NOINLINE _Bool truth_i64(int64_t x) { return (_Bool)x; }
static NOINLINE _Bool truth_u64(uint64_t x) { return (_Bool)x; }
static NOINLINE _Bool truth_ptr(const unsigned *p) { return (_Bool)p; }
static NOINLINE int truth_and(double x) { return x && truth_effect(); }

static int truth_vectors(void) {
  const uint32_t f32[]={0,0x80000000u,0x7fc00042u,0xffc00042u,0x7f800000u,0xff800000u,1,0x80000001u};
  const uint64_t f64[]={0,UINT64_C(0x8000000000000000),UINT64_C(0x7ff8000000000042),
    UINT64_C(0xfff8000000000042),UINT64_C(0x7ff0000000000000),UINT64_C(0xfff0000000000000),
    1,UINT64_C(0x8000000000000001)};
  for(unsigned i=0;i<sizeof f32/sizeof *f32;i++) {
    union { uint32_t b; float f; } s={.b=f32[i]};
    union { uint64_t b; double f; } d={.b=f64[i]};
    CHECK(truth_f32(s.f)==(i>=2) && truth_f64(d.f)==(i>=2) && truth_and(d.f)==(i>=2));
  }
  CHECK(truth_effects==6);
  CHECK(!truth_i64(0) && truth_i64(INT64_MIN) && !truth_u64(0) && truth_u64(UINT64_C(1)<<63));
  CHECK(!truth_ptr(NULL) && truth_ptr(&truth_effects));
  return 0;
}

int main(void) {
  CHECK(!truth_vectors());
  TEST(int8_t,s8,-97,-73);
  TEST(uint8_t,u8,233u,187u);
  TEST(int16_t,s16,-20003,-15555);
  TEST(uint16_t,u16,50003u,45001u);
  TEST(int32_t,s32,-1234567890,-876543210);
  TEST(uint32_t,u32,UINT32_C(4000000001),UINT32_C(3000000001));
  TEST(int64_t,s64,-INT64_C(400000000001),-INT64_C(300000000001));
  TEST(uint64_t,u64,UINT64_C(18000000000000000000),UINT64_C(17000000000000000000));
  uint64_t bits=UINT64_C(0xabcdef0180008080);
  CHECK(extend_s8(bits)==-128 && extend_u8(bits)==128);
  CHECK(extend_s16(bits)==-32640 && extend_u16(bits)==32896);
  CHECK(extend_s32(bits)==-INT64_C(2147450752) && extend_u32(bits)==UINT64_C(2147516544));
  bits=UINT64_C(0xffffffff7fff7f7f);
  CHECK(extend_s8(bits)==127 && extend_u8(bits)==127);
  CHECK(extend_s16(bits)==32639 && extend_u16(bits)==32639);
  CHECK(extend_s32(bits)==2147450751 && extend_u32(bits)==2147450751);
  bits=UINT64_C(0xaabbccdd00000000);
  CHECK(!extend_s8(bits) && !extend_u8(bits) && !extend_s16(bits) &&
        !extend_u16(bits) && !extend_s32(bits) && !extend_u32(bits));

  struct Layout a={17,55,1000};
  CHECK(access_member(&a)==870 && a.before==17 && a.signed_word==-130 && a.unsigned_word==1000);
  struct Bits b=other_storage((struct Bits){6,-3});
  CHECK(b.left==6 && b.right==-5);
  signed _BitInt(9) n=-211;
  CHECK(narrow(&n)==-211);
  volatile long x=-9876;
  CHECK(observed(&x)==-9876);
  int64_t y=-8732,*p=&y;
  CHECK(get_pointer(&p)==&y);
  puts("SCALAR_STORAGE_NATIVE_OK");
  return 0;
}
