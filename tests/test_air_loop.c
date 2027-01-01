#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_licm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#define N(x) (sizeof(x) / sizeof((x)[0]))
#define V(opcode, x, y, literal, mode) \
  {.op=AIR_##opcode, .type=AIR_U64, .a=x, .b=y, .imm=literal, .aux=mode}
#define ARG(i) V(ARG,0,0,i,0)
#define GET(i) V(VGET,0,0,i,0)
#define SET(i,v) V(VSET,v,0,i,0)
#define IMM(i) V(IMM,0,0,i,0)
#define ALU(op,x,y) V(op,x,y,0,0)
#define B(s,e,t,r,j) {.start=s,.end=e,.exit=AIR_##t,.result=r,.target=j}

#if defined(__linux__) && defined(__x86_64__)
static __attribute__((noinline)) uint64_t win_call(void *p, uint64_t x, uint64_t y, uint64_t z) {
  uint64_t (__attribute__((ms_abi)) *fn)(uint64_t,uint64_t,uint64_t)=p;
  return fn(x,y,z);
}
#endif

static uint64_t run(void *p, AirTarget target, uint64_t x, uint64_t y, uint64_t z) {
#if defined(__linux__) && defined(__x86_64__)
  if (target == AIR_TARGET_X64_WIN64) return win_call(p,x,y,z);
#else
  (void)target;
#endif
  uint64_t (*fn)(uint64_t,uint64_t,uint64_t)=p;
  return fn(x,y,z);
}

static int native_target(AirTarget t) {
#if defined(__linux__) && defined(__x86_64__)
  return t == AIR_TARGET_X64_SYSV || t == AIR_TARGET_X64_WIN64;
#elif defined(__linux__) && defined(__aarch64__)
  return t == AIR_TARGET_AARCH64;
#elif defined(__linux__) && defined(__riscv)
  return t == AIR_TARGET_RV64;
#else
  (void)t;
  return 0;
#endif
}

#if defined(__linux__)
static void *map_code(AirMachineCode code) {
  void *p=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,code.bytes,code.size);
  __builtin___clear_cache(p,(char *)p+code.size);
  assert(mprotect(p,code.size,PROT_READ|PROT_EXEC)==0);
  return p;
}
#endif

/* Carry a count through the latch and rotate the two live values. In
 * snapshot mode, the old a must survive overwriting its slot before b is
 * assigned. Coalescing the latch copy is fine; coalescing a and b is not. */
static void loop(int snapshot, int framed) {
  AirVar slots[4]={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}};
  uint8_t abi[3]={0};
  AirValue v[]={
    ARG(0),SET(0,0),ARG(1),SET(1,2),ARG(2),SET(2,4),
    GET(2),
    GET(0),GET(1),ALU(SUB,7,8),
    GET(0),GET(1),ALU(ADD,10,11),SET(0,12),SET(1,11),
    GET(2),IMM(1),ALU(SUB,15,16),SET(3,17),
    GET(3),SET(2,19),
  };
  if (snapshot) v[14].a=10;
  AirBlock b[]={B(0,6,NEXT,0,0),B(6,7,JNZ,6,3),B(7,10,RET,9,0),
                B(10,19,NEXT,0,0),B(19,21,JMP,0,1)};
  AirFunction f={.v=v,.nv=N(v),.block=b,.nb=N(b),.vars=slots,.nvars=N(slots),
                 .argc=N(abi),.param_f64=abi,.extra_frame=framed ? 16 : 0};
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_WASM64;t++) {
    AirMachineCode code={0};
    assert(air_compile_copy(t,&f,&code));
#if defined(__linux__)
    if (native_target(t)) {
      void *p=map_code(code);
      uint64_t seed=113;
      for (unsigned i=0;i<1024;i++) {
        uint64_t x=seed=seed*UINT64_C(6364136223846793005)+1;
        uint64_t y=seed=seed*UINT64_C(6364136223846793005)+1;
        unsigned n=i%65;
        uint64_t a=x,b0=y;
        for (unsigned j=0;j<n;j++) {
          uint64_t old=a;
          a+=b0;
          if (snapshot) b0=old;
        }
        assert(run(p,t,x,y,n)==a-b0);
      }
      assert(!munmap(p,code.size));
    }
#endif
    air_machine_code_dispose(&code);
  }
}

static void indexed(unsigned bits, int sign, int shared) {
  unsigned width=1u<<bits;
  AirValue v[]={ARG(0),ARG(1),ARG(2),IMM(bits),ALU(SHL,1,3),ALU(ADD,0,4),
                V(STORE,5,2,0,0),ALU(ADD,4,0),V(LOAD,7,0,0,0)};
  v[6].aux=width;
  v[8].aux=width | ((unsigned)sign<<4);
  if (shared) v[8].a=5;
  uint8_t abi[3]={0};
  AirBlock b=B(0,9,RET,8,0);
  AirFunction f={.v=v,.nv=N(v),.block=&b,.nb=1,.argc=N(abi),.param_f64=abi};
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_WASM64;t++) {
    AirMachineCode code={0};
    assert(air_compile_copy(t,&f,&code));
#if defined(__linux__)
    if (native_target(t)) {
      void *p=map_code(code);
      uint64_t array[20];
      uint64_t input=UINT64_C(0xbadc0ffee1e2e3e4);
      uint64_t mask=UINT64_MAX>>(64-8*width);
      uint64_t expected=input&mask;
      if (sign && (expected & (UINT64_C(1)<<(8*width-1)))) expected|=~mask;
      for (unsigned n=1;n<16;n++) {
        memset(array,0x55,sizeof array);
        assert(run(p,t,(uintptr_t)(array+1),n,input)==expected);
        unsigned char want[sizeof array];
        memset(want,0x55,sizeof want);
        memcpy(want+8+n*width,&input,width);
        assert(!memcmp(want,array,sizeof want));
      }
      assert(!munmap(p,code.size));
    }
#endif
    air_machine_code_dispose(&code);
  }
}

#if defined(__linux__)
/* An escaped raw frame pointer may be used to address a second slot.
 * Run emitted code so retaining the wrong value across the call fails. */
static void overwrite_neighbor(uint64_t *p, uint64_t value) {
  memcpy((char *)p-16,&value,sizeof value);
}
#if defined(__x86_64__)
static void __attribute__((ms_abi)) overwrite_neighbor_win(uint64_t *p, uint64_t value) {
  overwrite_neighbor(p,value);
}
#endif

static void frame_escape(int homes) {
  uint8_t abi[3]={0};
  AirValue v[]={ARG(0),ARG(1),ARG(2),V(FRAME_ADDR,0,0,(uint64_t)-32,0),
                V(FRAME_ADDR,0,0,(uint64_t)-16,0),V(STORE,3,1,0,8),
                V(STORE,4,0,0,8),V(LOAD,3,0,0,8),V(CALL,2,0,0,0),
                V(LOAD,3,0,0,8),ALU(ADD,7,9)};
  AirCall call={.nargs=2};
  AirCallArg args[]={{.val=4},{.val=0}};
  AirBlock b=B(0,N(v),RET,10,0);
  AirFunction f={.v=v,.nv=N(v),.block=&b,.nb=1,.argc=N(abi),.param_f64=abi,
                 .calls=&call,.ncalls=1,.call_args=args,.ncall_args=N(args),
                 .frame_size=32};
  if (homes) {
    v[3].imm=16; v[4].imm=32;
    f.frame_size=0; f.neg_span=32;
  }
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_RV64;t++) {
    if (!native_target(t)) continue;
    AirMachineCode code={0};
    assert(air_compile_copy(t,&f,&code));
    void *p=map_code(code);
    uintptr_t callback=(uintptr_t)overwrite_neighbor;
#if defined(__x86_64__)
    if (t==AIR_TARGET_X64_WIN64) callback=(uintptr_t)overwrite_neighbor_win;
#endif
    uint64_t seed=113;
    for (unsigned i=0;i<1024;i++) {
      uint64_t x=seed=seed*UINT64_C(6364136223846793005)+1;
      uint64_t y=seed=seed*UINT64_C(6364136223846793005)+1;
      assert(run(p,t,x,y,callback)==x+y);
    }
    assert(!munmap(p,code.size));
    air_machine_code_dispose(&code);
  }
}

#if defined(__x86_64__)
static void atomic_rmw_discard(void) {
  static const unsigned opcode[] = {0x00,0x28,0x20,0x08,0x30};
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_X64_WIN64;t++)
    for (unsigned width=1;width<=8;width*=2)
      for (unsigned op=0;op<N(opcode);op++)
        for (int used=0;used<2;used++) {
          uint8_t abi[3]={0};
          AirValue v[]={ARG(0),ARG(1),ARG(2),V(ATOMIC_RMW,0,1,0,width|(op<<4))};
          /* Keep the source live in the discard case: it must not be clobbered. */
          AirBlock b=B(0,N(v),RET,used?3:1,0);
          AirFunction f={.v=v,.nv=N(v),.block=&b,.nb=1,.argc=N(abi),.param_f64=abi};
          AirMachineCode code={0};
          assert(air_compile_copy(t,&f,&code));
          unsigned locked=0;
          for (size_t j=0;j+2<code.size;j++) {
            if (code.bytes[j]!=0xf0) continue;
            size_t k=j+1;
            if (code.bytes[k]==0x66) k++;
            if ((code.bytes[k]&0xf0)==0x40) k++;
            const unsigned expected=used ? 0x0f : opcode[op]+(width!=1);
            assert(k+1<code.size && code.bytes[k]==expected);
            if (used)
              assert(code.bytes[k+1]==(op<2 ? (width==1?0xc0:0xc1)
                                           : (width==1?0xb0:0xb1)));
            locked++;
          }
          assert(locked==1);
          void *p=map_code(code);
          uint64_t mask=UINT64_MAX>>(64-width*8), seed=113;
          for (unsigned i=0;i<256;i++) {
            uint64_t data=seed=seed*UINT64_C(6364136223846793005)+1;
            uint64_t val=seed=seed*UINT64_C(6364136223846793005)+1;
            unsigned off=(i*width)&7, shift=8*off;
            uint64_t before=data, old=(data>>shift)&mask;
            uint64_t next=op==0?old+val:op==1?old-val:op==2?old&val:
                          op==3?old|val:old^val;
            assert(run(p,t,(uintptr_t)&data+off,val,0)==(used?old:val));
            assert(data==((before&~(mask<<shift))|((next&mask)<<shift)));
          }
          assert(!munmap(p,code.size));
          air_machine_code_dispose(&code);
        }
}
#endif

static void atomic_cas(void) {
  for (unsigned width=1;width<=8;width*=2) {
    uint8_t abi[3]={0};
    AirValue v[]={ARG(0),ARG(1),ARG(2),V(ATOMIC_CAS,0,1,0,width)};
    v[3].c=2;
    AirBlock b=B(0,N(v),RET,3,0);
    AirFunction f={.v=v,.nv=N(v),.block=&b,.nb=1,.argc=N(abi),.param_f64=abi};
    uint64_t mask=UINT64_MAX>>(64-width*8);
    for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_RV64;t++) {
      if (!native_target(t)) continue;
      AirMachineCode code={0};
      assert(air_compile_copy(t,&f,&code));
      void *p=map_code(code);
      uint64_t seed=113;
      for (unsigned i=0;i<1024;i++) {
        uint64_t data=seed=seed*UINT64_C(6364136223846793005)+1;
        uint64_t replacement=seed=seed*UINT64_C(6364136223846793005)+1;
        unsigned off=(i*width)&7, shift=8*off;
        uint64_t old=(data>>shift)&mask, before=data;
        assert(run(p,t,(uintptr_t)&data+off,old^1,replacement)==old);
        assert(data==before);
        assert(run(p,t,(uintptr_t)&data+off,old|~mask,replacement)==old);
        assert(data==((before&~(mask<<shift))|((replacement&mask)<<shift)));
      }
      assert(!munmap(p,code.size));
      air_machine_code_dispose(&code);
    }
  }
}
#endif

/* A switch latch counts iterations; bootstrap LICM can hoist the frame load
 * plus add despite the bounded memory write at another offset. Compare the
 * generated functions, including the zero-trip entry. */
static void licm_switch_mem(int overlap, int unsafe_div) {
  uint8_t abi[3]={0};
  AirValue v[]={
    ARG(0),SET(0,0),IMM(0),SET(1,2),V(FRAME_ADDR,0,0,(uint64_t)-8,0),
    ARG(1),V(STORE,4,5,0,8),ALU(ZERO,0,0),
    V(FRAME_ADDR,0,0,(uint64_t)-16,0),V(MEMORY,8,0,4,air_memory_aux(AIR_MEM_FILL_BYTE,37)),
    V(FRAME_ADDR,0,0,(uint64_t)-8,0),V(LOAD,10,0,0,8),IMM(7),ALU(ADD,11,12),
    GET(1),ALU(ADD,14,13),SET(1,15),GET(0),IMM(1),ALU(SUB,17,18),SET(0,19),
    GET(1)
  };
  if(overlap) v[8].imm=(uint64_t)-12,v[9].imm=5; /* One byte overlaps. */
  if(unsafe_div) v[12].imm=0,v[13].op=AIR_UDIV;
  AirBlock b[]={B(0,8,JNZ,7,2),B(8,21,SWITCH,19,0),B(21,22,RET,21,0)};
  AirSwitch sw={.count=1,.default_block=1};
  AirSwitchCase key={.key=0,.block=2};
  AirVar slots[2]={{.type=AIR_U64},{.type=AIR_U64}};
  AirFunction f={.nv=N(v),.vcap=N(v),.v=malloc(sizeof v),.block=b,.nb=N(b),
    .argc=3,.param_f64=abi,.nvars=N(slots),.varcap=N(slots),.vars=malloc(sizeof slots),
    .frame_size=16,.nswitches=1,.switches=&sw,.nswitch_cases=1,.switch_cases=&key};
  assert(f.v && f.vars);
  memcpy(f.v,v,sizeof v); memcpy(f.vars,slots,sizeof slots);
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  const size_t orig_nv=f.nv;
  for(unsigned phase=0;phase<2;phase++) {
    if(phase) {
      int want=!overlap && !unsafe_div;
      assert(air_licm(&f,&a,2)==want);
      assert(air_valid(&f));
      if(want) assert(f.nv>orig_nv && f.v[b[0].end-1].op==AIR_VSET);
    }
    for(AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_RV64;t++) {
      if(!native_target(t)) continue;
      AirMachineCode code={0};
      assert(air_compile_copy(t,&f,&code));
#if defined(__linux__)
      void *p=map_code(code);
      for(unsigned j=0;j<130;j++) {
        unsigned n=unsafe_div?0:j%65;
        uint64_t x=j*UINT64_C(0x9e3779b97f4a7c15)+5;
        uint64_t y=overlap?(x&~UINT64_C(255))|37:x;
        assert(run(p,t,n,x,0)==n*(y+7));
      }
      assert(!munmap(p,code.size));
#endif
      air_machine_code_dispose(&code);
    }
  }
  free(a.last); free(a.reg); free(a.spill); free(f.v); free(f.vars);
}

static void masked_branch(uint64_t mask, int dynamic, int equal, int shared) {
  AirValue v[] = {ARG(0),ARG(1),ALU(AND,0,1),IMM(0),
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=2,.b=3,.aux=equal?AIR_CC_EQ:AIR_CC_NE},
    IMM(19),IMM(42)};
  if (!dynamic) v[1]=(AirValue)V(IMM,0,0,mask,0);
  if (equal==2) v[4]=(AirValue){.op=AIR_ZERO,.type=AIR_BOOL,.a=2};
  uint8_t abi[]={0,0};
  AirBlock b[]={B(0,5,JNZ,4,2),B(5,6,RET,5,0),B(6,7,RET,6,0)};
  if (shared) {
    /* Keep an earlier real use of the AND via a virtual slot. */
    AirValue extra[]={v[0],v[1],v[2],SET(0,2),v[3],v[4],v[5],GET(0)};
    extra[5].b=4;
    AirBlock blocks[]={B(0,6,JNZ,5,2),B(6,7,RET,6,0),B(7,8,RET,7,0)};
    AirVar slot={.type=AIR_U64};
    AirFunction f={.v=extra,.nv=N(extra),.block=blocks,.nb=N(blocks),
      .argc=2,.param_f64=abi,.vars=&slot,.nvars=1};
    for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_RV64;t++) {
      AirMachineCode code={0};
      assert(air_compile_copy(t,&f,&code));
#if defined(__linux__)
      if (native_target(t)) {
        void *p=map_code(code);
        for (unsigned k=0;k<64;k++) {
          uint64_t bit=UINT64_C(1)<<k, q=bit & (dynamic?UINT64_C(0xa6c094129817433b):mask);
          assert(run(p,t,bit,UINT64_C(0xa6c094129817433b),0)==
                 ((equal ? q==0 : q!=0) ? q : 19));
        }
        assert(!munmap(p,code.size));
      }
#endif
      air_machine_code_dispose(&code);
    }
    return;
  }
  AirFunction f={.v=v,.nv=N(v),.block=b,.nb=N(b),.argc=2,.param_f64=abi};
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_RV64;t++) {
    AirMachineCode code={0};
    assert(air_compile_copy(t,&f,&code));
#if defined(__linux__)
    if (native_target(t)) {
      void *p=map_code(code);
      for (unsigned k=0;k<64;k++) {
        uint64_t bit=UINT64_C(1)<<k, q=bit & (dynamic?UINT64_C(0xa6c094129817433b):mask);
        assert(run(p,t,bit,UINT64_C(0xa6c094129817433b),0)==
               ((equal ? q==0 : q!=0) ? 42 : 19));
      }
      assert(!munmap(p,code.size));
    }
#endif
    air_machine_code_dispose(&code);
  }
}

int main(void) {
  licm_switch_mem(0,0); licm_switch_mem(1,0); licm_switch_mem(0,1);
  loop(0,0); loop(0,1);
  loop(1,0); loop(1,1);
  for (unsigned i=0;i<4;i++)
    for (int s=0;s<2;s++)
      for (int shared=0;shared<2;shared++) indexed(i,s,shared);
#if defined(__linux__)
  frame_escape(0);
  frame_escape(1);
  atomic_cas();
#if defined(__x86_64__)
  atomic_rmw_discard();
#endif
#endif
  for (int eq=0;eq<2;eq++) {
    masked_branch(0xc0,0,eq,0);
    masked_branch(UINT64_C(1)<<63,0,eq,0);
    masked_branch(UINT64_C(0xffffffff80000001),0,eq,0);
    masked_branch(UINT64_C(0x4444444400000003),0,eq,0);
    masked_branch(0,1,eq,0);
    masked_branch(0,1,eq,1);
  }
  masked_branch(0xc0,0,2,0); /* Explicit zero predicate, including RV64. */
  puts("AIR_LOOP_PASS");
}
