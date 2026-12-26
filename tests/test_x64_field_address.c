/* Same code executed through both x64 ABIs. The member hint is optional:
 * changing it must not change arithmetic, memory width or multiply-used values. */
#undef NDEBUG
#include "air/air.h"
#include "air/x64_layout.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static size_t test(AirTarget abi, int hint, int disp, unsigned logscale, int store,
                   int shared) {
  /* Base + (index << logscale) + disp. shared=1 needs the inner ADD twice;
     shared=2 needs the shift after the load. Both must survive. */
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=logscale},
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)(int64_t)disp},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=5,.aux=hint},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0xd3},
    {.op=store ? AIR_STORE : AIR_NOP,.type=AIR_U64,.a=6,.b=7,.aux=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=1},
    {.op=AIR_XOR,.type=AIR_U64,.a=9,.b=shared==1 ? 4u : 3u},
  };
  AirBlock block = {.end=11,.exit=AIR_RET,.result=shared ? 10u : 9u};
  AirVar slots[2]={{.type=AIR_U64},{.type=AIR_U64}};
  uint8_t abi_arg[2]={0};
  AirFunction f={.v=v,.nv=11,.vcap=11,.block=&block,.nb=1,.bcap=1,
                 .vars=slots,.nvars=2,.varcap=2,.argc=2,.param_cap=2,.param_f64=abi_arg};
  AirMachineCode code={0};
  assert(air_compile_copy(abi,&f,&code));
  void *mem=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);
  memcpy(mem,code.bytes,code.size);
  assert(mprotect(mem,code.size,PROT_READ|PROT_EXEC)==0);
  uint64_t (*fn)(uintptr_t,int64_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t,int64_t)=mem;
  uint8_t bytes[2048];
  for (int i=0;i<2048;i++) bytes[i]=(uint8_t)(33*i+3);
  uint8_t *base=bytes+1000;
  for (int idx=-37;idx<=37;idx++) {
    ptrdiff_t off=idx*(1<<logscale);
    uint8_t *p=base+off+disp;
    *p=(uint8_t)(91*idx);
    uint64_t expected=store ? 0xd3 : *p;
    if (shared==1) expected^=(uintptr_t)(base+off);
    if (shared==2) expected^=(uint64_t)off;
    uint64_t result=abi==AIR_TARGET_X64_WIN64 ? ms((uintptr_t)base,idx) : fn((uintptr_t)base,idx);
    assert(result==expected && (!store || *p==0xd3));
  }
  size_t size=code.size;
  assert(munmap(mem,code.size)==0);
  air_machine_code_dispose(&code);
  return size;
}

/* Keep the index independently live over the memory consumers, so replacing
 * an address with its base does not increase pressure. Test the escape and
 * volatile negatives, a second array sharing the shifted index, and both
 * signed displacement endpoints that fit the fixture. */
static size_t test_multi(AirTarget abi,int enabled,int common,int reject,
                         int shift,int disp,unsigned flags) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=shift},
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=3},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=4},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)(int64_t)disp},
    {.op=common?AIR_NOP:AIR_ADD,.type=AIR_U64,.a=5,.b=6,.aux=AIR_ADD_FIELD_HINT},
    {.op=AIR_LOAD,.type=AIR_U64,.a=common?5:7,.aux=1},
    {.op=common?AIR_ADD:AIR_NOP,.type=AIR_U64,.a=2,.b=4},
    {.op=AIR_STORE,.type=AIR_U64,.a=common?9:7,.b=8,.aux=1 | (reject==2?AIR_MEM_VOLATILE:0)},
    {.op=AIR_XOR,.type=AIR_U64,.a=8,.b=reject==1?(common?4:7):1}
  };
  if(!common && reject==3) { /* Make the address require two newly live leaves. */
    v[11].b=8;
  }
  AirBlock block={.end=12,.exit=AIR_RET,.result=11};
  uint8_t abi_arg[3]={0};
  AirX64OptStats stats={0};
  AirFunction f={.v=v,.nv=12,.vcap=12,.block=&block,.nb=1,.bcap=1,
    .argc=3,.param_cap=3,.param_f64=abi_arg,.x64_opt_stats=&stats,
    .x64_opt_flags=flags|(enabled?AIR_X64_OPT_MULTI_ADDRESS:0)};
  AirMachineCode code={0};
  assert(air_compile_copy(abi,&f,&code));
  if(enabled && !reject) {
    assert(stats.multi_address_groups==1 && stats.multi_address_uses==2);
  } else assert(stats.multi_address_groups==0);
  void *mem=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);
  memcpy(mem,code.bytes,code.size);
  assert(mprotect(mem,code.size,PROT_READ|PROT_EXEC)==0);
  uint64_t (*fn)(uintptr_t,int64_t,uintptr_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t,int64_t,uintptr_t)=mem;
  unsigned char a[2048], b[2048];
  for(int j=-37;j<=37;j++) {
    int off=j*(1<<shift);
    unsigned char *p=a+1000+off+(common?0:disp);
    unsigned char *q=common?b+1000+off:p;
    *q=0; *p=(unsigned char)(91*j+123);
    unsigned char val=*p;
    uint64_t expected=val^(reject==1?(common?(uint64_t)(int64_t)off:(uintptr_t)p):
                                         reject==3?val:(uint64_t)(int64_t)j);
    uint64_t actual=abi==AIR_TARGET_X64_WIN64?
           ms((uintptr_t)(a+1000),j,(uintptr_t)(b+1000)):
           fn((uintptr_t)(a+1000),j,(uintptr_t)(b+1000));
    assert(actual==expected && *q==val);
  }
  size_t size=code.size;
  assert(munmap(mem,code.size)==0);
  air_machine_code_dispose(&code);
  return size;
}

static uint64_t escape_expected;
static uint64_t escape_check(uint64_t a) { assert(a==escape_expected); return *(unsigned char *)(uintptr_t)a; }
static uint64_t __attribute__((ms_abi)) escape_check_ms(uint64_t a) {return escape_check(a);}

/* Opaque call arguments and the exit operand are not represented by the
 * scalar memory consumer list. Both must leave the address materialized. */
static void test_escape(AirTarget abi,int call) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=3,.aux=1},
    {.op=AIR_STORE,.type=AIR_U64,.a=3,.b=4,.aux=1},
    {.op=call?AIR_CALL:AIR_NOP,.type=AIR_U64,.a=2}
  };
  AirCall ac={.nargs=1};
  AirCallArg ca={.val=3};
  AirBlock b={.end=7,.exit=AIR_RET,.result=call?6:3};
  uint8_t abi_arg[3]={0};
  AirX64OptStats stats={0};
  AirFunction f={.v=v,.nv=7,.vcap=7,.block=&b,.nb=1,.bcap=1,
    .argc=3,.param_cap=3,.param_f64=abi_arg,.x64_opt_stats=&stats,
    .calls=&ac,.ncalls=call,.callcap=1,.call_args=&ca,.ncall_args=call,.call_argcap=1,
    .x64_opt_flags=AIR_X64_OPT_MULTI_ADDRESS};
  AirMachineCode mc={0};assert(air_compile_copy(abi,&f,&mc));
  assert(!stats.multi_address_groups);
  void *mem=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,mc.bytes,mc.size);assert(!mprotect(mem,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*sys)(uint64_t,uint64_t,uintptr_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t,uint64_t,uintptr_t)=mem;
  unsigned char bytes[16]={0};
  for(unsigned j=0;j<16;j++) {
    bytes[j]=9*j+2;escape_expected=(uintptr_t)(bytes+j);
    uint64_t got=abi==AIR_TARGET_X64_WIN64?ms((uintptr_t)bytes,j,(uintptr_t)escape_check_ms):
                                           sys((uintptr_t)bytes,j,(uintptr_t)escape_check);
    assert(got==(call?bytes[j]:escape_expected));
  }
  assert(!munmap(mem,mc.size));air_machine_code_dispose(&mc);
}

static void test_modulo(AirTarget abi,unsigned shift,uint64_t delta,int sub) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=shift},
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=delta},
    {.op=sub?AIR_SUB:AIR_ADD,.type=AIR_U64,.a=4,.b=5},
    {.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=1},
    {.op=AIR_STORE,.type=AIR_U64,.a=6,.b=7,.aux=1},
    {.op=AIR_XOR,.type=AIR_U64,.a=7,.b=1}
  };
  AirBlock b={.end=10,.exit=AIR_RET,.result=9};
  uint8_t abi_arg[2]={0};
  AirFunction f={.v=v,.nv=10,.vcap=10,.block=&b,.nb=1,.bcap=1,
    .argc=2,.param_cap=2,.param_f64=abi_arg,.x64_opt_flags=AIR_X64_OPT_MULTI_ADDRESS};
  AirMachineCode mc={0};assert(air_compile_copy(abi,&f,&mc));
  void *mem=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,mc.bytes,mc.size);assert(!mprotect(mem,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*sys)(uint64_t,uint64_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t,uint64_t)=mem;
  unsigned char data=93;
  uint64_t idx=UINT64_MAX;
  for(unsigned j=0;j<128;j++,idx=idx*UINT64_C(6364136223846793005)+1) {
    /* All arithmetic on integers modulo 64 bits, even when the intermediate
     * arithmetic creates a noncanonical address. The final address is valid. */
    uint64_t base=(uintptr_t)&data-(idx<<shift)-(sub?UINT64_C(0)-delta:delta);
    uint64_t got=abi==AIR_TARGET_X64_WIN64?ms(base,idx):sys(base,idx);
    assert(got==(idx^data));
  }
  assert(!munmap(mem,mc.size));air_machine_code_dispose(&mc);
}
static uint64_t call_helper(uint64_t x) { return x * 3 + 7; }
static uint64_t __attribute__((ms_abi)) call_helper_ms(uint64_t x) { return call_helper(x); }

/* Verify new addressing-mode formations on both SysV and Win64:
 * - Complex materialized LEA: (base + idx*scale) + disp, ((a+b)+c)+disp, (idx<<s)+disp
 * - Distributive index offset: base + ((idx + c) << s)
 * - AIR_MUL by 2/4/8 folded into SIB scale
 * - Frame base + scaled index + disp ([rbp + idx*scale + fdisp])
 * - Single-base disp folded across AIR_CALL (p->field = fn(x))
 * - Multi-use float64 load/store and chained field offsets (p+d1, p+d2)
 * - Folding inside blocks preceded by AIR_RAW_ASM label markers (and NOT across them)
 * - SIB+disp folded into mem-ALU/CMP and AIR_MEMCPY_SMALL (4B/8B/16B) */
static void test_extended_addrmodes(AirTarget abi) {
  /* 1. Materialized 3-component scaled LEA: (base + (idx << 3)) + 24 */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64,.imm=0},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=3},
      {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=2},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
      {.op=AIR_IMM,.type=AIR_U64,.imm=24},
      {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=5},
    };
    AirBlock b = {.end=7,.exit=AIR_RET,.result=6};
    uint8_t abi_arg[2] = {0};
    AirFunction f = {.v=v,.nv=7,.vcap=7,.block=&b,.nb=1,.bcap=1,
                     .argc=2,.param_cap=2,.param_f64=abi_arg};
    AirMachineCode mc = {0};
    assert(air_compile_copy(abi, &f, &mc));
    /* Single lea + mov + ret is compact (< 24 bytes). */
    assert(mc.size <= 24);
    void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc.bytes, mc.size);
    assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
    uint64_t (*sys)(uint64_t, uint64_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t, uint64_t) = mem;
    for (int64_t x = -10; x <= 10; x++) {
      uint64_t base = UINT64_C(0x123456789abcdef0) + (uint64_t)x * 17;
      uint64_t idx = (uint64_t)x;
      uint64_t exp = base + (idx << 3) + 24;
      uint64_t got = abi == AIR_TARGET_X64_WIN64 ? ms(base, idx) : sys(base, idx);
      assert(got == exp);
    }
    assert(!munmap(mem, mc.size));
    air_machine_code_dispose(&mc);
  }

  /* 2. No-base LEA: (idx << 2) + 0x68 */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64,.imm=0},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0x68},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=3},
    };
    AirBlock b = {.end=5,.exit=AIR_RET,.result=4};
    uint8_t abi_arg[1] = {0};
    AirFunction f = {.v=v,.nv=5,.vcap=5,.block=&b,.nb=1,.bcap=1,
                     .argc=1,.param_cap=1,.param_f64=abi_arg};
    AirMachineCode mc = {0};
    assert(air_compile_copy(abi, &f, &mc));
    void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc.bytes, mc.size);
    assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
    uint64_t (*sys)(uint64_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t) = mem;
    for (int64_t x = -50; x <= 50; x++) {
      uint64_t exp = ((uint64_t)x << 2) + 0x68;
      uint64_t got = abi == AIR_TARGET_X64_WIN64 ? ms((uint64_t)x) : sys((uint64_t)x);
      assert(got == exp);
    }
    assert(!munmap(mem, mc.size));
    air_machine_code_dispose(&mc);
  }

  /* 3. Distributive index offset + MUL scale: base + ((idx - 1) * 4) + 8 */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64,.imm=0},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_SUB,.type=AIR_U64,.a=1,.b=2},
      {.op=AIR_IMM,.type=AIR_U64,.imm=4},
      {.op=AIR_MUL,.type=AIR_U64,.a=3,.b=4},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=5},
      {.op=AIR_IMM,.type=AIR_U64,.imm=8},
      {.op=AIR_ADD,.type=AIR_U64,.a=6,.b=7},
      {.op=AIR_LOAD,.type=AIR_U64,.a=8,.aux=4},
    };
    AirBlock b = {.end=10,.exit=AIR_RET,.result=9};
    uint8_t abi_arg[2] = {0};
    AirFunction f = {.v=v,.nv=10,.vcap=10,.block=&b,.nb=1,.bcap=1,
                     .argc=2,.param_cap=2,.param_f64=abi_arg};
    AirMachineCode mc = {0};
    assert(air_compile_copy(abi, &f, &mc));
    void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc.bytes, mc.size);
    assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
    uint64_t (*sys)(uintptr_t, int64_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t, int64_t) = mem;
    uint32_t arr[32];
    for (uint32_t i = 0; i < 32; i++) arr[i] = 0x1000u + i * 37u;
    for (int64_t i = 0; i < 20; i++) {
      uint64_t exp = arr[i + 1]; /* ((i - 1)*4 + 8) == (i + 1)*4 */
      uint64_t got = abi == AIR_TARGET_X64_WIN64 ? ms((uintptr_t)arr, i) : sys((uintptr_t)arr, i);
      assert(got == exp);
    }
    assert(!munmap(mem, mc.size));
    air_machine_code_dispose(&mc);
  }

  /* 4. Frame base + scaled index: stack array buf[idx] */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64,.imm=0}, /* idx 0..7 */
      {.op=AIR_ARG,.type=AIR_U64,.imm=1}, /* val */
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)(int64_t)-64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=3},
      {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=3},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=4},
      {.op=AIR_STORE,.type=AIR_U64,.a=5,.b=1,.aux=8},
      {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)(int64_t)-64},
      {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=3},
      {.op=AIR_ADD,.type=AIR_U64,.a=7,.b=8},
      {.op=AIR_LOAD,.type=AIR_U64,.a=9,.aux=8},
    };
    AirBlock b = {.end=11,.exit=AIR_RET,.result=10};
    uint8_t abi_arg[2] = {0};
    AirFunction f = {.v=v,.nv=11,.vcap=11,.block=&b,.nb=1,.bcap=1,
                     .argc=2,.param_cap=2,.param_f64=abi_arg,.frame_size=64};
    AirMachineCode mc = {0};
    assert(air_compile_copy(abi, &f, &mc));
    void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc.bytes, mc.size);
    assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
    uint64_t (*sys)(uint64_t, uint64_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t, uint64_t) = mem;
    for (uint64_t idx = 0; idx < 8; idx++) {
      uint64_t val = UINT64_C(0xdeadbeef00000000) + idx * 12345;
      uint64_t got = abi == AIR_TARGET_X64_WIN64 ? ms(idx, val) : sys(idx, val);
      assert(got == val);
    }
    assert(!munmap(mem, mc.size));
    air_machine_code_dispose(&mc);
  }

  /* 5. Single-base disp folded across AIR_CALL: p->field = fn(arg) */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64,.imm=0}, /* base ptr */
      {.op=AIR_ARG,.type=AIR_U64,.imm=1}, /* x */
      {.op=AIR_ARG,.type=AIR_U64,.imm=2}, /* fn */
      {.op=AIR_IMM,.type=AIR_U64,.imm=16},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
      {.op=AIR_CALL,.type=AIR_U64,.a=2,.aux=0},
      {.op=AIR_STORE,.type=AIR_U64,.a=4,.b=5,.aux=8},
    };
    AirCall ac = {.nargs=1};
    AirCallArg ca = {.val=1};
    AirBlock b = {.end=7,.exit=AIR_RET,.result=5};
    uint8_t abi_arg[3] = {0};
    AirFunction f = {.v=v,.nv=7,.vcap=7,.block=&b,.nb=1,.bcap=1,
                     .argc=3,.param_cap=3,.param_f64=abi_arg,
                     .calls=&ac,.ncalls=1,.callcap=1,.call_args=&ca,.ncall_args=1,.call_argcap=1};
    AirMachineCode mc = {0};
    assert(air_compile_copy(abi, &f, &mc));
    void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc.bytes, mc.size);
    assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
    uint64_t (*sys)(uintptr_t, uint64_t, uintptr_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t, uint64_t, uintptr_t) = mem;
    uint64_t buf[4] = {0, 0, 0, 0};
    uint64_t got = abi == AIR_TARGET_X64_WIN64
        ? ms((uintptr_t)buf, 11, (uintptr_t)call_helper_ms)
        : sys((uintptr_t)buf, 11, (uintptr_t)call_helper);
    assert(got == 40 && buf[2] == 40 && buf[0] == 0 && buf[1] == 0);
    assert(!munmap(mem, mc.size));
    air_machine_code_dispose(&mc);
  }

  /* 6. Multi-use chained field accesses (p = base+16; x = p[0]; y = p[8]) + mem-ALU with SIB */
  {
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_U64,.imm=0}, /* base */
      {.op=AIR_ARG,.type=AIR_U64,.imm=1}, /* idx */
      {.op=AIR_IMM,.type=AIR_U64,.imm=16},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=2}, /* p = base + 16 */
      {.op=AIR_LOAD,.type=AIR_U64,.a=3,.aux=8}, /* p[0] */
      {.op=AIR_IMM,.type=AIR_U64,.imm=8},
      {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=5}, /* p + 8 */
      {.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=8}, /* p[1] */
      {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=7}, /* sum */
      {.op=AIR_IMM,.type=AIR_U64,.imm=3},
      {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=9},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=10},
      {.op=AIR_LOAD,.type=AIR_U64,.a=11,.aux=8}, /* base[idx] */
      {.op=AIR_ADD,.type=AIR_U64,.a=8,.b=12}, /* sum += base[idx] (mem-ALU SIB!) */
    };
    AirBlock b = {.end=14,.exit=AIR_RET,.result=13};
    uint8_t abi_arg[2] = {0};
    AirX64OptStats stats = {0};
    AirFunction f = {.v=v,.nv=14,.vcap=14,.block=&b,.nb=1,.bcap=1,
                     .argc=2,.param_cap=2,.param_f64=abi_arg,.x64_opt_stats=&stats,
                     .x64_opt_flags=AIR_X64_OPT_MULTI_ADDRESS|AIR_X64_OPT_REMAT};
    AirMachineCode mc = {0};
    assert(air_compile_copy(abi, &f, &mc));
    assert(stats.multi_address_groups == 1 && stats.multi_address_uses == 2);
    void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    memcpy(mem, mc.bytes, mc.size);
    assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
    uint64_t (*sys)(uintptr_t, uint64_t) = mem;
    uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t, uint64_t) = mem;
    uint64_t arr[8] = {10, 20, 30, 40, 50, 60, 70, 80};
    for (uint64_t idx = 0; idx < 8; idx++) {
      uint64_t exp = arr[2] + arr[3] + arr[idx];
      uint64_t got = abi == AIR_TARGET_X64_WIN64 ? ms((uintptr_t)arr, idx) : sys((uintptr_t)arr, idx);
      assert(got == exp);
    }
    assert(!munmap(mem, mc.size));
    air_machine_code_dispose(&mc);
  }
}

/* Verify generalized x64_bind_slot_results (post-VSET live use, plus negative
 * clobber/overlap safety) and terminal X64_RET_RAX across local & global RA. */
static void test_slot_result_and_ret_rax(void) {
  static const unsigned alloc_flags[] = {0, AIR_X64_OPT_GLOBAL_REGALLOC};
  for (unsigned ai = 0; ai < AIR_ARRAY_COUNT(alloc_flags); ai++) {
    /* Case 1: ++p; sum += *p in a loop (def stays live past VSET) + terminal return in RAX. */
    {
      AirVar vars[3] = {{.type=AIR_U64,.uses=4},{.type=AIR_U64,.uses=4},{.type=AIR_U64,.uses=4}};
      AirValue v[] = {
        /* block 0: p = arg0, n = arg1, acc = 0 */
        {.op=AIR_ARG,.type=AIR_U64,.imm=0},
        {.op=AIR_ARG,.type=AIR_U64,.imm=1},
        {.op=AIR_IMM,.type=AIR_U64,.imm=0},
        {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},
        {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=1},
        {.op=AIR_VSET,.type=AIR_U64,.a=2,.imm=2},
        /* block 1: if (n == 0) goto 3 */
        {.op=AIR_VGET,.type=AIR_U64,.imm=1},
        {.op=AIR_IMM,.type=AIR_U64,.imm=0},
        {.op=AIR_ICMP,.type=AIR_U64,.a=6,.b=7,.aux=AIR_CC_NE},
        /* block 2: p2 = p + 1; VSET(p, p2); byte = LOAD1(p2); acc += byte; n -= 1; goto 1 */
        {.op=AIR_VGET,.type=AIR_U64,.imm=0},
        {.op=AIR_IMM,.type=AIR_U64,.imm=1},
        {.op=AIR_ADD,.type=AIR_U64,.a=9,.b=10},
        {.op=AIR_VSET,.type=AIR_U64,.a=11,.imm=0},
        {.op=AIR_LOAD,.type=AIR_U64,.a=11,.aux=1},
        {.op=AIR_VGET,.type=AIR_U64,.imm=2},
        {.op=AIR_ADD,.type=AIR_U64,.a=14,.b=13},
        {.op=AIR_VSET,.type=AIR_U64,.a=15,.imm=2},
        {.op=AIR_VGET,.type=AIR_U64,.imm=1},
        {.op=AIR_SUB,.type=AIR_U64,.a=17,.b=10},
        {.op=AIR_VSET,.type=AIR_U64,.a=18,.imm=1},
        /* block 3: return acc + 7 (terminal ADD -> X64_RET_RAX) */
        {.op=AIR_VGET,.type=AIR_U64,.imm=2},
        {.op=AIR_IMM,.type=AIR_U64,.imm=7},
        {.op=AIR_ADD,.type=AIR_U64,.a=20,.b=21},
      };
      AirBlock b[] = {
        {.start=0,.end=6,.exit=AIR_NEXT},
        {.start=6,.end=9,.exit=AIR_JNZ,.result=8,.target=2},
        {.start=9,.end=20,.exit=AIR_JMP,.target=1},
        {.start=20,.end=23,.exit=AIR_RET,.result=22},
      };
      /* Swap block 1 JNZ fallthrough -> block 3 cleanly by adding JMP 3 in block 1? Wait:
         JNZ target=2 falls through to block 2! So put exit in block 2, loop body in block 3. */
      b[1] = (AirBlock){.start=6,.end=9,.exit=AIR_JNZ,.result=8,.target=3};
      b[2] = (AirBlock){.start=20,.end=23,.exit=AIR_RET,.result=22};
      b[3] = (AirBlock){.start=9,.end=20,.exit=AIR_JMP,.target=1};
      /* Keep value ranges monotonic with block indices: reorder v into block order! */
      AirValue vo[23];
      memcpy(vo, v, 9 * sizeof *vo);
      memcpy(vo + 9, v + 20, 3 * sizeof *vo);
      vo[11].a = 9; vo[11].b = 10;
      memcpy(vo + 12, v + 9, 11 * sizeof *vo);
      for (unsigned j = 12; j < 23; j++) {
        int ar = air_arity(vo[j].op);
        if (ar >= 1) vo[j].a += 3;
        if (ar >= 2) vo[j].b += 3;
      }
      b[2] = (AirBlock){.start=9,.end=12,.exit=AIR_RET,.result=11};
      b[3] = (AirBlock){.start=12,.end=23,.exit=AIR_JMP,.target=1};
      uint8_t abi_arg[2] = {0, 0};
      AirFunction f = {.v=vo,.nv=23,.vcap=23,.block=b,.nb=4,.bcap=4,
                       .vars=vars,.nvars=3,.varcap=3,.argc=2,.param_cap=2,
                       .param_f64=abi_arg,.x64_opt_flags=alloc_flags[ai]};
      assert(air_valid(&f));
      AirAllocation a = {0}; X64Layout L = {0};
      assert(air_optimize(&f, &a) && x64_allocate(&f, &a, &L));
      assert(a.spill[11] == X64_RET_RAX);
      /* p2 (value 14) must be bound directly to p's register home despite post-VSET LOAD use! */
      assert(a.var_reg[0] >= 0 && a.reg[14] == a.var_reg[0]);
      free(L.arg_is_reg); free(L.arg_loc); x64_layout_free_plans(&L);
      free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
      air_allocation_segments_dispose(&a);

      AirMachineCode mc = {0};
      assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc));
      void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
      assert(mem != MAP_FAILED);
      memcpy(mem, mc.bytes, mc.size);
      assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
      uint64_t (*fn)(const uint8_t *, uint64_t) = mem;
      uint8_t buf[8] = {99, 10, 20, 30, 40, 50, 60, 70};
      assert(fn(buf, 0) == 7);
      assert(fn(buf, 4) == 7 + 10 + 20 + 30 + 40);
      assert(fn(buf, 7) == 7 + 10 + 20 + 30 + 40 + 50 + 60 + 70);
      assert(!munmap(mem, mc.size));
      air_machine_code_dispose(&mc);
    }

    /* Case 2 (negative safety): second VSET overwrites var while def is still live;
     * and earlier VGET still live past def. Both must produce exact results! */
    {
      AirVar vars[1] = {{.type=AIR_U64,.uses=6}};
      AirValue v[] = {
        /* block 0 */
        {.op=AIR_ARG,.type=AIR_U64,.imm=0},
        {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},
        /* block 1: old = VGET(0); v2 = old + 10; VSET(0, v2); VSET(0, old + 100);
         * return old*1000 + v2*10 + VGET(0) */
        {.op=AIR_VGET,.type=AIR_U64,.imm=0},       /* 2: old */
        {.op=AIR_IMM,.type=AIR_U64,.imm=10},       /* 3 */
        {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=3},     /* 4: v2 = old + 10 */
        {.op=AIR_VSET,.type=AIR_U64,.a=4,.imm=0},  /* 5 */
        {.op=AIR_IMM,.type=AIR_U64,.imm=100},      /* 6 */
        {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=6},     /* 7: old + 100 */
        {.op=AIR_VSET,.type=AIR_U64,.a=7,.imm=0},  /* 8 */
        {.op=AIR_VGET,.type=AIR_U64,.imm=0},       /* 9: old + 100 */
        {.op=AIR_IMM,.type=AIR_U64,.imm=1000},     /* 10 */
        {.op=AIR_MUL,.type=AIR_U64,.a=2,.b=10},    /* 11: old * 1000 */
        {.op=AIR_MUL,.type=AIR_U64,.a=4,.b=3},     /* 12: v2 * 10 */
        {.op=AIR_ADD,.type=AIR_U64,.a=11,.b=12},   /* 13 */
        {.op=AIR_ADD,.type=AIR_U64,.a=13,.b=9},    /* 14 */
      };
      AirBlock b[] = {
        {.start=0,.end=2,.exit=AIR_JMP,.target=1},
        {.start=2,.end=15,.exit=AIR_RET,.result=14},
      };
      uint8_t abi_arg[1] = {0};
      AirFunction f = {.v=v,.nv=15,.vcap=15,.block=b,.nb=2,.bcap=2,
                       .vars=vars,.nvars=1,.varcap=1,.argc=1,.param_cap=1,
                       .param_f64=abi_arg,.x64_opt_flags=alloc_flags[ai]};
      assert(air_valid(&f));
      AirMachineCode mc = {0};
      assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc));
      void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
      assert(mem != MAP_FAILED);
      memcpy(mem, mc.bytes, mc.size);
      assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
      uint64_t (*fn)(uint64_t) = mem;
      for (uint64_t x = 0; x < 20; x++) {
        uint64_t exp = x * 1000 + (x + 10) * 10 + (x + 100);
        assert(fn(x) == exp);
      }
      assert(!munmap(mem, mc.size));
      air_machine_code_dispose(&mc);
    }
  }
}

/* Verify dead frame-storage reclamation + broadened SysV frameless leaf
 * promotion (switch + store + ZEXT(AIR_ARG) + dead frame_size = 16). */
static void test_frameless_switch_leaf_and_dead_frame(void) {
  AirVar vars[3] = {{.type=AIR_U64,.uses=3},{.type=AIR_U64,.uses=3},{.type=AIR_U64,.uses=3}};
  AirSwitchCase cases[2] = {{.key=1,.block=1,.span=0},{.key=2,.block=2,.span=0}};
  AirSwitch sw[1] = {{.start=0,.count=2,.default_block=3}};
  AirValue v[] = {
    /* block 0: capture incoming args first (matching cir_air.c entry layout),
     * then ZEXT/VSET into AirVars and switch(ZEXT4(arg3)). */
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},        /* 0: arg0 */
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},        /* 1: arg1 */
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},        /* 2: arg2 */
    {.op=AIR_ARG,.type=AIR_U64,.imm=3},        /* 3: arg3 */
    {.op=AIR_ZEXT,.type=AIR_U64,.a=0,.aux=4},  /* 4: zext(arg0) */
    {.op=AIR_VSET,.type=AIR_U64,.a=4,.imm=0},  /* 5: var0 */
    {.op=AIR_ZEXT,.type=AIR_U64,.a=1,.aux=4},  /* 6: zext(arg1) */
    {.op=AIR_VSET,.type=AIR_U64,.a=6,.imm=1},  /* 7: var1 */
    {.op=AIR_VSET,.type=AIR_U64,.a=2,.imm=2},  /* 8: var2 */
    {.op=AIR_ZEXT,.type=AIR_U64,.a=3,.aux=4},  /* 9: zext(arg3) */
    /* block 1: ((uint32_t*)v2)[v1] = (uint32_t)v0; ret 1 */
    {.op=AIR_VGET,.type=AIR_U64,.imm=2},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=2},
    {.op=AIR_SHL,.type=AIR_U64,.a=11,.b=12},
    {.op=AIR_ADD,.type=AIR_U64,.a=10,.b=13},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_STORE,.type=AIR_U64,.a=14,.b=15,.aux=4},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    /* block 2: ((uint16_t*)v2)[v1] = (uint16_t)v0; ret 2 */
    {.op=AIR_VGET,.type=AIR_U64,.imm=2},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_SHL,.type=AIR_U64,.a=19,.b=20},
    {.op=AIR_ADD,.type=AIR_U64,.a=18,.b=21},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_STORE,.type=AIR_U64,.a=22,.b=23,.aux=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=2},
    /* block 3: ret 0 */
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
  };
  AirBlock b[] = {
    {.start=0,.end=10,.exit=AIR_SWITCH,.result=9,.target=0},
    {.start=10,.end=18,.exit=AIR_RET,.result=17},
    {.start=18,.end=26,.exit=AIR_RET,.result=25},
    {.start=26,.end=27,.exit=AIR_RET,.result=26},
  };
  uint8_t abi_arg[4] = {0, 0, 0, 0};
  AirFunction f = {.v=v,.nv=27,.vcap=27,.block=b,.nb=4,.bcap=4,
                   .switches=sw,.nswitches=1,.switchcap=1,
                   .switch_cases=cases,.nswitch_cases=2,.switch_casecap=2,
                   .vars=vars,.nvars=3,.varcap=3,.argc=4,.param_cap=4,
                   .param_f64=abi_arg,.frame_size=16,.cir_frame_private=1 /* dead promoted locals */};
  assert(air_valid(&f));
  AirAllocation a = {0}; X64Layout L = {0};
  assert(air_optimize(&f, &a) && x64_allocate(&f, &a, &L));
  /* Verify IR metadata populated by air_liveness_block. */
  assert(a.uses != NULL && a.block_flags != NULL);
  assert((a.block_flags[0] & (AIR_BLK_VALID | AIR_BLK_HAS_VSET)) == (AIR_BLK_VALID | AIR_BLK_HAS_VSET));
  assert((a.block_flags[1] & (AIR_BLK_VALID | AIR_BLK_HAS_ADDR_OP | AIR_BLK_HAS_LOAD_STORE)) ==
         (AIR_BLK_VALID | AIR_BLK_HAS_ADDR_OP | AIR_BLK_HAS_LOAD_STORE));
  assert(!(a.block_flags[0] & AIR_BLK_HAS_FRAME_ADDR));
  /* Dead frame_size=16 must be reclaimed -> frameless with 0 callee-saved pushes! */
  assert(L.leaf_noframe == 1);
  assert(L.n_saved_gprs == 0);
  free(L.arg_is_reg); free(L.arg_loc); x64_layout_free_plans(&L);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  air_allocation_segments_dispose(&a);

  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc));
  assert(mc.size > 0 && mc.bytes[0] != 0x55 /* no push rbp */);
  void *mem = mmap(NULL, mc.size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, mc.bytes, mc.size);
  assert(!mprotect(mem, mc.size, PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t, uint64_t, void *, uint64_t) = mem;
  uint32_t out32[4] = {0};
  uint16_t out16[4] = {0};
  assert(fn(0xdeadbeefULL | (0x1234ULL << 32), 2, out32, 1) == 1);
  assert(out32[2] == 0xdeadbeefU);
  assert(fn(0x12345678ULL, 3, out16, 2) == 2);
  assert(out16[3] == 0x5678U);
  assert(fn(0, 0, out32, 99) == 0);
  assert(!munmap(mem, mc.size));
  air_machine_code_dispose(&mc);
}

/* A value without segments still owns reg[value], even in a function with
 * segmented allocation. Keep the old index alive until its address use. */
static void test_slot_result_mixed_segments(void) {
  AirVar var={.type=AIR_U64};
  AirValue v[]={{.op=AIR_VGET,.type=AIR_U64},{.op=AIR_IMM,.type=AIR_U64,.imm=1},
     {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},{.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
     {.op=AIR_VSET,.type=AIR_U64,.a=2}};
  AirBlock b={.end=5,.exit=AIR_RET,.result=3};
  AirFunction f={.v=v,.nv=5,.vars=&var,.nvars=1,.block=&b,.nb=1};
  unsigned last[]={4,4,5,6,5},off[]={0,0,0,1,1,1};
  int reg[]={12,-1,2,3,-1},spill[]={-1,-1,-1,-1,-1},vr=12;
  AirSegment sg={.start=2,.end=5,.reg=2,.spill=-1};
  AirAllocation a={.last=last,.reg=reg,.spill=spill,.var_reg=&vr,
      .saved_gprs=1u<<12,.seg_off=off,.segments=&sg};
  X64Layout l={0};
  x64_bind_slot_results(&f,&a,&l,0);
  assert(reg[2]==2 && sg.reg==2); /* old index survives in R12 */
  v[3].a=2;last[0]=3; /* old index dies at the def; rebinding is legal */
  x64_bind_slot_results(&f,&a,&l,0);
  assert(reg[2]==12 && sg.reg==12);
}

/* frame_sub only measures fixed storage. Every return after a dynamic stack
 * allocation must restore RSP even when dead frame reclamation eliminated the
 * last fixed slot. Exercise both exits and both x64 calling conventions. */
static void test_dynamic_return(AirTarget abi,int dynamic,int fixed) {
  uint8_t param[1]={0};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=37},
    {.op=AIR_STACK_ALLOC,.type=AIR_U64,.a=1,.aux=32},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x94},
    {.op=AIR_STORE,.type=AIR_U64,.a=2,.b=3,.aux=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=67},
    {.op=AIR_STACK_ALLOC,.type=AIR_U64,.a=5,.aux=64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=17},
    {.op=AIR_STORE,.type=AIR_U64,.a=6,.b=7,.aux=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=33},
  };
  if(!dynamic) v[2].op=v[4].op=v[6].op=v[8].op=AIR_NOP;
  AirBlock blocks[]={{.end=5,.exit=AIR_JNZ,.result=0,.target=2},
                     {.start=5,.end=9,.exit=AIR_RET,.result=7},
                     {.start=9,.end=10,.exit=AIR_RET,.result=9}};
  AirFunction f={.v=v,.nv=10,.vcap=10,.block=blocks,.nb=3,.bcap=3,
                 .param_f64=param,.argc=1,.param_cap=1,.frame_size=16,
                 .cir_frame_private=1,.extra_frame=fixed?32:0};
  assert(air_valid(&f));
  if(abi==AIR_TARGET_X64_SYSV) {
    AirAllocation a={0};X64Layout l={0};
    assert(air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
    assert(!!l.dynamic_stack==dynamic && (l.frame_sub>0)==fixed);
    assert(!!l.leaf_noframe==(!dynamic&&!fixed));
    free(l.arg_is_reg);free(l.arg_loc);x64_layout_free_plans(&l);
    free(a.last);free(a.reg);free(a.spill);free(a.var_reg);free(a.var_slot);
    air_allocation_segments_dispose(&a);
  }
  AirMachineCode mc={0};assert(air_compile_copy(abi,&f,&mc));
  void *p=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);memcpy(p,mc.bytes,mc.size);assert(!mprotect(p,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t)=p;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t)=p;
  for(unsigned n=0;n<16;n++){unsigned x=n&1;assert((abi==AIR_TARGET_X64_SYSV?fn(x):ms(x))==(x?33u:17u));}
  assert(!munmap(p,mc.size));air_machine_code_dispose(&mc);
}

int main(void) {
  for (int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++)
    for(int dynamic=0;dynamic<2;dynamic++)for(int fixed=0;fixed<2;fixed++)
      test_dynamic_return(abi,dynamic,fixed);
  test_slot_result_and_ret_rax();
  test_slot_result_mixed_segments();
  test_frameless_switch_leaf_and_dead_frame();
  static const unsigned shifts[]={0,1,3,4,63};
  static const uint64_t edges[]={0,INT32_MAX,UINT64_C(1)<<31,
    UINT64_MAX-UINT32_C(2147483647),UINT64_C(1)<<63,UINT64_MAX};
  for(int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++) {
    test_extended_addrmodes(abi);
    test_escape(abi,0);test_escape(abi,1);
    for(unsigned j=0;j<AIR_ARRAY_COUNT(shifts);j++)
      for(unsigned k=0;k<AIR_ARRAY_COUNT(edges);k++)
        for(int sub=0;sub<2;sub++) test_modulo(abi,shifts[j],edges[k],sub);
  }
  static const unsigned allocators[]={0,AIR_X64_OPT_GLOBAL_REGALLOC,
      AIR_X64_OPT_GRAPH_REGALLOC|AIR_X64_OPT_GRAPH_FAST_AOT,
      AIR_X64_OPT_GLOBAL_REGALLOC|AIR_X64_OPT_REMAT};
  static const int multi_disps[]={-129,-64,64,129};
  for(unsigned a=0;a<AIR_ARRAY_COUNT(allocators);a++)
  for(int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++)
    for(int common=0;common<2;common++)
      for(int reject=0;reject<4;reject++) {
        if(common && reject==3) continue;
        for(int shift=1;shift<=3;shift++)
          for(unsigned di=0;di<AIR_ARRAY_COUNT(multi_disps);di++) {
            int disp=multi_disps[di];
            size_t stock=test_multi(abi,0,common,reject,shift,disp,allocators[a]);
            size_t multi=test_multi(abi,1,common,reject,shift,disp,allocators[a]);
            /* Stock now folds (base+idx*scale)+disp into a single LEA (shrinking
             * stock itself by 7-9 bytes); multi eliminates that LEA instruction
             * (saving 1 instruction and 1 address temporary) and stays <= stock
             * on common-shift and SysV disp8, or within +8 bytes when repeating
             * a SIB+disp32/Win64 operand. MOVZX r32 saves an additional byte
             * in stock's low-register non-SIB load, unlike a SIB form that
             * still needs a REX index/base extension. */
            if(!reject && !a) {
              if(common || (abi==AIR_TARGET_X64_SYSV && disp>=-128 && disp<=127))
                assert(multi <= stock);
              else
                assert(multi <= stock + 8u);
            }
          }
      }
  static const int disps[]={-301,-128,-1,0,1,127,300};
  for (int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++)
    for (unsigned shift=0;shift<=3;shift++)
      for (unsigned j=0;j<AIR_ARRAY_COUNT(disps);j++)
        for (int store=0;store<2;store++)
          for (int shared=0;shared<3;shared++) {
            size_t original=test(abi,0,disps[j],shift,store,shared);
            size_t hinted=test(abi,AIR_ADD_FIELD_HINT,disps[j],shift,store,shared);
            if (!shared && !store && shift && disps[j]) assert(hinted<=original); /* hinting must never pessimize; unhinted can now fold too */
          }
}
