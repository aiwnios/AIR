#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <math.h>
#include <string.h>
#include <sys/mman.h>

static void *load(const char *text, AirTarget target, size_t *size) {
  AirTextProgram *p = air_text_parse(text, strlen(text), NULL);
  assert(p);
  AirMachineCode code = {0};
  assert(air_compile(target, air_text_function(p), &code));
  void *mem = mmap(NULL, code.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.size);
  assert(mprotect(mem, code.size, PROT_READ|PROT_EXEC) == 0);
  *size = code.size;
  air_machine_code_dispose(&code);
  air_text_free(p);
  return mem;
}

static float plus(float x, float y) { return x+y; }
static float __attribute__((ms_abi)) ms_plus(float x, float y) { return x+y; }
int main(void) {
  const char *test = "air 3\nfn f f32 f32 f32\nslot f32\nslot f32\nblock 0\n"
    "0 = arg f32 0 0 0 0 0\n1 = arg f32 0 0 0 0 1\n"
    "2 = vset f32 0 0 0 0 1\n3 = fadd f32 0 1 0 0 0\n"
    "4 = vset f32 3 0 0 0 0\nnext\n"
    "block 1\n5 = vget f32 0 0 0 0 0\n6 = vget f32 0 0 0 0 1\n"
    "7 = fsub f32 5 6 0 0 0\nret 7\n";
  const char *mem = "air 3\nfn f f32 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = load f32 0 0 0 36 0\n3 = fneg f32 2 0 0 0 0\n"
    "4 = store u64 1 3 0 36 0\nret 3\n";
  const char *conv = "air 3\nfn f f64 f64\nblock 0\n0 = arg f64 0 0 0 0 0\n"
    "1 = fconvert f32 0 0 0 0 0\n2 = fconvert f64 1 0 0 0 0\nret 2\n";
  const char *cmp = "air 3\nfn f bool f32 f32\nblock 0\n"
    "0 = arg f32 0 0 0 0 0\n1 = arg f32 0 0 0 0 1\n"
    "2 = fcmp bool 0 1 0 2 0\nret 2\n";
  const char *from_u64 = "air 3\nfn f f32 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = u2f f32 0 0 0 0 0\nret 1\n";
  const char *call = "air 3\nfn f f32 u64 f32 f32\ncallarg 1 1\ncallarg 2 1\n"
    "call 0 2 1 0 0 0 0 -1 0 0\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg f32 0 0 0 0 1\n2 = arg f32 0 0 0 0 2\n"
    "3 = call f32 0 0 0 0 0\nret 3\n";
  /* F32 values carried as same-width signed integers (the HolyC ABI). */
  const char *int_abi = "air 3\nfn f u64 i64\nblock 0\n"
    "0 = arg i64 0 0 0 0 0\n1 = bitcast_i2f f32 0 0 0 0 0\n"
    "2 = fneg f32 1 0 0 0 0\n3 = bitcast_f2i u64 2 0 0 0 0\nret 3\n";
  const char *i2f_abi = "air 3\nfn f u64 i64\nblock 0\n"
    "0 = arg i64 0 0 0 0 0\n1 = i2f f32 0 0 0 0 0\n"
    "2 = bitcast_f2i u64 1 0 0 0 0\nret 2\n";
  const char *f2i_abi = "air 3\nfn f i64 i64\nblock 0\n"
    "0 = arg i64 0 0 0 0 0\n1 = bitcast_i2f f32 0 0 0 0 0\n"
    "2 = f2i i64 1 0 0 0 0\nret 2\n";
  const char *f2d_abi = "air 3\nfn f f64 i64\nblock 0\n"
    "0 = arg i64 0 0 0 0 0\n1 = bitcast_i2f f32 0 0 0 0 0\n"
    "2 = fconvert f64 1 0 0 0 0\nret 2\n";
  const char *d2f_abi = "air 3\nfn f u64 f64\nblock 0\n"
    "0 = arg f64 0 0 0 0 0\n1 = fconvert f32 0 0 0 0 0\n"
    "2 = bitcast_f2i u64 1 0 0 0 0\nret 2\n";
  const char *bad = "air 3\nfn f f32 f32 f64\nblock 0\n"
    "0 = arg f32 0 0 0 0 0\n1 = arg f64 0 0 0 0 1\n"
    "2 = fadd f32 0 1 0 0 0\nret 2\n";
  assert(!air_text_parse(bad,strlen(bad),NULL));
  AirTextProgram *vp=air_text_parse(call,strlen(call),NULL);
  assert(vp);
  AirFunction *vf=air_text_function(vp);
  AirMachineCode code={0};
  vf->calls[0].is_vararg=1;
  vf->calls[0].vararg_fixed=1;
  assert(!air_compile_copy(AIR_TARGET_X64_SYSV,vf,&code)); /* second F32 is not promoted */
  vf->calls[0].vararg_fixed=3;
  assert(!air_compile_copy(AIR_TARGET_X64_SYSV,vf,&code)); /* beyond end */
  vf->calls[0].vararg_fixed=2;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,vf,&code));
  air_machine_code_dispose(&code);
  air_text_free(vp);
  AirTextProgram *p = air_text_parse(test,strlen(test),NULL);
  assert(p && air_compile_copy(AIR_TARGET_AARCH64,air_text_function(p),&code));
  air_machine_code_dispose(&code);
  assert(air_compile_copy(AIR_TARGET_RV64,air_text_function(p),&code));
  air_machine_code_dispose(&code);
  air_text_free(p);
  size_t n;
  /* Do not let GCC merge calls through pointers with different ABIs. */
  for (int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++) {
    int ms=abi==AIR_TARGET_X64_WIN64;
    void *entry=load(test,abi,&n);
    float (*f)(float,float)=entry;
    float (__attribute__((ms_abi)) *volatile mf)(float,float)=entry;
    assert((ms?mf(16777216.0f,1.0f):f(16777216.0f,1.0f))==0.0f);
    assert((ms?mf(1.0f,0.5f):f(1.0f,0.5f))==0.5f);
    munmap(entry,n);
    entry=load(mem,abi,&n);
    float (*move)(float*,void*)=entry;
    float (__attribute__((ms_abi)) *volatile mmove)(float*,void*)=entry;
    float x=3.0f;
    struct { float f; unsigned canary; } y={0.0f,0xdeadbeef};
    assert((ms?mmove(&x,&y):move(&x,&y))==-3.0f && y.f==-3.0f && y.canary==0xdeadbeef);
    munmap(entry,n);
    entry=load(conv,abi,&n);
    double (*cast)(double)=entry;
    double (__attribute__((ms_abi)) *volatile mcast)(double)=entry;
    assert((ms?mcast(16777217.0):cast(16777217.0))==16777216.0);
    munmap(entry,n);
    entry=load(cmp,abi,&n);
    unsigned long (*lt)(float,float)=entry;
    unsigned long (__attribute__((ms_abi)) *volatile mlt)(float,float)=entry;
    assert((ms?mlt(1.0f,2.0f):lt(1.0f,2.0f))==1);
    assert((ms?mlt(NAN,2.0f):lt(NAN,2.0f))==0);
    munmap(entry,n);
    entry=load(from_u64,abi,&n);
    float (*u2f)(uint64_t)=entry;
    float (__attribute__((ms_abi)) *volatile mu2f)(uint64_t)=entry;
    uint64_t seed=UINT64_C(0x5326aac425);
    for (unsigned i=0;i<10000;i++) {
      seed ^= seed<<13; seed ^= seed>>7; seed ^= seed<<17;
      uint64_t v=i ? seed : UINT64_MAX;
      assert((ms?mu2f(v):u2f(v))==(float)v);
    }
    munmap(entry,n);
    entry=load(call,abi,&n);
    float (*invoke)(uintptr_t,float,float)=entry;
    float (__attribute__((ms_abi)) *volatile minvoke)(uintptr_t,float,float)=entry;
    assert((ms?minvoke((uintptr_t)ms_plus,2.5f,4.0f):invoke((uintptr_t)plus,2.5f,4.0f))==6.5f);
    munmap(entry,n);
    entry=load(int_abi,abi,&n);
    uint64_t (*iabi)(int64_t)=entry;
    uint64_t (__attribute__((ms_abi)) *volatile miabi)(int64_t)=entry;
    assert((ms?miabi(0x3fc00000):iabi(0x3fc00000))==UINT64_C(0xbfc00000));
    assert((ms?miabi((int64_t)UINT64_C(0x80000000)):iabi((int64_t)UINT64_C(0x80000000)))==0);
    munmap(entry,n);
    entry=load(i2f_abi,abi,&n);
    uint64_t (*i2f)(int64_t)=entry;
    uint64_t (__attribute__((ms_abi)) *volatile mi2f)(int64_t)=entry;
    for (int64_t v=-1000;v<=1000;v+=37) {
      float fv=(float)v; uint32_t u; memcpy(&u,&fv,4);
      assert((ms?mi2f(v):i2f(v))==u);
    }
    munmap(entry,n);
    entry=load(f2i_abi,abi,&n);
    int64_t (*f2i)(int64_t)=entry;
    int64_t (__attribute__((ms_abi)) *volatile mf2i)(int64_t)=entry;
    assert((ms?mf2i(0x3fc00000):f2i(0x3fc00000))==1);
    assert((ms?mf2i((int64_t)UINT64_C(0xc0200000)):f2i((int64_t)UINT64_C(0xc0200000)))==-2);
    munmap(entry,n);
    entry=load(f2d_abi,abi,&n);
    double (*f2d)(int64_t)=entry;
    double (__attribute__((ms_abi)) *volatile mf2d)(int64_t)=entry;
    assert((ms?mf2d(0x3fc00000):f2d(0x3fc00000))==1.5);
    munmap(entry,n);
    entry=load(d2f_abi,abi,&n);
    uint64_t (*d2f)(double)=entry;
    uint64_t (__attribute__((ms_abi)) *volatile md2f)(double)=entry;
    assert((ms?md2f(2.25):d2f(2.25))==UINT64_C(0x40100000));
    munmap(entry,n);
  }
  return 0;
}
