#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

static AirTextProgram *parse(const char *text) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(text,strlen(text),&e);
  if (!p) fprintf(stderr,"parse %u: %s\n%s\n", e.line,e.message,text);
  assert(p);
  return p;
}

static AirMachineCode compile(const char *text, AirTarget target) {
  AirTextProgram *p=parse(text);
  AirMachineCode code={0};
  assert(air_compile_copy(target,air_text_function(p),&code));
  assert(code.size);
  air_text_free(p);
  return code;
}

static void register_parity(const char *suffix, AirType type, AirOp op) {
  char text[320];
  int n=snprintf(text,sizeof text,"air 2\n.func %s f(%s %%a, %s %%b) {\n"
                 ".reg %s %%sum;\nadd%s %%sum, %%a, %%b;\nret %%sum;\n}\n",
                 suffix,suffix,suffix,suffix,suffix);
  assert(n>0 && (size_t)n<sizeof text);
  AirTextProgram *p=parse(text);
  AirFunction *read=air_text_function(p);
  assert(read->nv==3 && read->v[2].op==op && read->v[2].type==type);
  AirValue values[]={{.op=AIR_ARG,.type=type},{.op=AIR_ARG,.type=type,.imm=1},
                     {.op=op,.type=type,.a=0,.b=1}};
  AirBlock block={.start=0,.end=3,.exit=AIR_RET,.result=2};
  AirVar slots[]={{.type=type},{.type=type},{.type=type}};
  int fp=type==AIR_F32 || type==AIR_F64;
  uint8_t abi[]={(uint8_t)fp,(uint8_t)fp};
  AirFunction c={.v=values,.nv=3,.vcap=3,.block=&block,.nb=1,.bcap=1,
                 .vars=slots,.nvars=3,.varcap=3,.argc=2,.param_cap=2,
                 .param_f64=abi,.ret_f64=fp};
  unsigned end=type==AIR_F32?AIR_TARGET_X64_WIN64:AIR_TARGET_RV64;
  for (unsigned target=AIR_TARGET_X64_SYSV;target<=end;target++) {
    AirMachineCode a={0},b={0};
    assert(air_compile_copy(target,read,&a));
    assert(air_compile_copy(target,&c,&b));
    assert(a.size==b.size && !memcmp(a.bytes,b.bytes,a.size));
    air_machine_code_dispose(&a);
    air_machine_code_dispose(&b);
  }
  air_text_free(p);
}

#if defined(__linux__) && defined(__x86_64__)
static void *load(const char *text, size_t *size) {
  AirMachineCode code=compile(text,AIR_TARGET_X64_SYSV);
  void *p=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,code.bytes,code.size);
  assert(mprotect(p,code.size,PROT_READ|PROT_EXEC)==0);
  *size=code.size;
  air_machine_code_dispose(&code);
  return p;
}

static uint64_t step(uint64_t *x) {
  *x ^= *x<<13; *x ^= *x>>7; *x ^= *x<<17;
  return *x;
}

static int64_t widen(uint64_t value,unsigned width) {
  uint64_t mask=(UINT64_C(1)<<width)-1, sign=UINT64_C(1)<<(width-1);
  value &= mask;
  return (value&sign)?(int64_t)value-(int64_t)(mask+1):(int64_t)value;
}

static void fuzz(const char *type,unsigned width,int is_signed) {
  char text[1024];
  size_t n;
  uint64_t seed=UINT64_C(123456789), mask=(UINT64_C(1)<<width)-1;
  static const char *names[]={"add","mul","sar","sdiv","smod","udiv","umod"};
  for (unsigned j=0;j<sizeof names/sizeof names[0];j++) {
    snprintf(text,sizeof text,"air 3\nfn f %s %s %s\nblock 0\n"
      "0 = arg %s 0 0 0 0 0\n1 = arg %s 0 0 0 0 1\n2 = %s %s 0 1 0 0 0\nret 2\n",
      type,type,type,type,type,names[j],type);
    uint64_t (*fn)(uint64_t,uint64_t)=load(text,&n);
    for (unsigned k=0;k<2000;k++) {
      uint64_t a=step(&seed), b=step(&seed), a0=a&mask, b0=b&mask, expect;
      int64_t sa=widen(a,width),sb=widen(b,width);
      if (k==0) { a=a0=UINT64_C(1)<<(width-1); sa=widen(a,width); b=b0=mask; sb=-1; }
      if (j==2) b=b0=b0%width;
      if (j>=3 && !b0) b=b0=1,sb=1;
      switch(j) {
      case 0: expect=a0+b0; break;
      case 1: expect=a0*b0; break;
      case 2: expect=(uint64_t)(sa>>b0); break;
      case 3: expect=(uint64_t)(sa/sb); break;
      case 4: expect=(uint64_t)(sa%sb); break;
      case 5: expect=a0/b0; break;
      default: expect=a0%b0; break;
      }
      expect &= mask;
      if (is_signed) expect=(uint64_t)widen(expect,width);
      assert(fn(a,b)==expect);
    }
    munmap((void*)fn,n);
  }
  snprintf(text,sizeof text,"air 3\nfn f i64 %s\nslot %s\nblock 0\n"
    "0 = arg %s 0 0 0 0 0\n1 = vset %s 0 0 0 0 0\nnext\n"
    "block 1\n2 = vget %s 0 0 0 0 0\n3 = copy i64 2 0 0 0 0\nret 3\n",
    type,type,type,type,type);
  uint64_t (*fn)(uint64_t)=load(text,&n);
  assert(fn(UINT64_MAX)==(is_signed?UINT64_MAX:mask));
  munmap((void*)fn,n);
}
#endif

int main(void) {
  register_parity(".s8",AIR_I8,AIR_ADD); register_parity(".u8",AIR_U8,AIR_ADD);
  register_parity(".s16",AIR_I16,AIR_ADD); register_parity(".u16",AIR_U16,AIR_ADD);
  register_parity(".s32",AIR_I32,AIR_ADD); register_parity(".u32",AIR_U32,AIR_ADD);
  register_parity(".s64",AIR_I64,AIR_ADD); register_parity(".u64",AIR_U64,AIR_ADD);
  register_parity(".f32",AIR_F32,AIR_FADD); register_parity(".f64",AIR_F64,AIR_FADD);
  const char *too_big="air 2\n.func .u8 f() {\nret 256;\n}\n";
  assert(!air_text_parse(too_big,strlen(too_big),NULL));
  const char *mixed="air 3\nfn f i8 i8\nblock 0\n0 = arg i8 0 0 0 0 0\n"
    "1 = imm i8 0 0 0 0 1\n2 = add i8 0 1 0 0 0\nret 2\n";
  for (unsigned target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_RV64;target++) {
    AirMachineCode code=compile(mixed,target);
    air_machine_code_dispose(&code);
  }
#if defined(__linux__) && defined(__x86_64__)
  fuzz("i8",8,1); fuzz("u8",8,0);
  fuzz("i16",16,1); fuzz("u16",16,0);
  fuzz("i32",32,1); fuzz("u32",32,0);
#endif
  return 0;
}
