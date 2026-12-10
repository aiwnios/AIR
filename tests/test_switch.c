#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include "air/block_ir.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))

static void dispatch(int mode) {
  /* Dense checked, dense proven, sparse, and dense with a default hole. */
  static const int64_t keys[][8] = {
    {-4,-3,-1,0,1,2,3,4},
    {0,1,2,3,4,5,6,7},
    {INT64_MIN,-23009,-3,0,15,9422,10000000,INT64_MAX},
    {0,1,2,4,5,6,7,8},
  };
  AirValue v[12]={{.op=AIR_ARG,.type=AIR_I64}};
  AirBlock b[10]={{.start=0,.end=1,.exit=AIR_SWITCH}};
  if (mode == 1) {
    v[1] = (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=7};
    v[2] = (AirValue){.op=AIR_AND,.type=AIR_I64,.a=0,.b=1};
    b[0].end=3; b[0].result=2;
  }
  unsigned nv=b[0].end;
  AirSwitchCase cases[8];
  for (unsigned i=0;i<8;i++) cases[i]=(AirSwitchCase){(uint64_t)keys[mode][i],i+1};
  for (unsigned k=1;k<LENGTH(b);k++) {
    v[nv]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=k};
    b[k]=(AirBlock){.start=nv,.end=nv+1,.exit=AIR_RET,.result=nv};
    nv++;
  }
  uint8_t param[]={0};
  AirSwitch sw={0,8,9};
  AirFunction f={.v=v,.nv=nv,.block=b,.nb=LENGTH(b),.argc=1,.param_f64=param,
                 .switches=&sw,.nswitches=1,.switch_cases=cases,.nswitch_cases=8};
  assert(air_valid(&f));
  AirSwitchPlan p=air_switch_plan(&f,b);
  assert(!!p.span==(mode!=2));
  if (p.span) assert(p.guarded==(mode!=1));
  cases[1].key=cases[0].key;
  assert(!air_valid(&f));
  cases[1].key=(uint64_t)keys[mode][1];
  sw.default_block=LENGTH(b);
  assert(!air_valid(&f));
  sw.default_block=9;

  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_WASM64;t++) {
    AirMachineCode code={0};
    assert(air_compile_copy(t,&f,&code) && code.size>0);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv))
    int native=
#if defined(__x86_64__)
      t==AIR_TARGET_X64_SYSV || t==AIR_TARGET_X64_WIN64;
#elif defined(__aarch64__)
      t==AIR_TARGET_AARCH64;
#else
      t==AIR_TARGET_RV64;
#endif
    if (native) {
      void *entry=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(entry!=MAP_FAILED);
      memcpy(entry,code.bytes,code.size);
      __builtin___clear_cache(entry,(char *)entry+code.size);
      assert(mprotect(entry,code.size,PROT_READ|PROT_EXEC)==0);
      uint64_t random=7;
      for (unsigned i=0;i<2048;i++) {
        random=random*UINT64_C(6364136223846793005)+1;
        uint64_t input=i<40 ? (uint64_t)i-16 :
                       i<64 ? (uint64_t)keys[mode][(i-40)%8] : random;
        if (i==64) input=UINT64_C(1)<<32;
        uint64_t bits=mode==1?input&7:input, expected=9;
        for (unsigned j=0;j<LENGTH(cases);j++) if (bits==cases[j].key) expected=j+1;
        uint64_t got;
#if defined(__x86_64__)
        if (t==AIR_TARGET_X64_WIN64) {
          uint64_t (__attribute__((ms_abi)) *win)(uint64_t)=entry;
          got=win(input);
        } else
#endif
        {
          uint64_t (*fn)(uint64_t)=entry;
          got=fn(input);
        }
        assert(got==expected);
      }
      assert(munmap(entry,code.size)==0);
    }
#endif
    air_machine_code_dispose(&code);
  }
}

int main(void) {
  for (int mode=0;mode<4;mode++) dispatch(mode);
  const char *ir="air 3\nfn f i64 i64\nswitchcase -1 1\nswitchmap 0 1 2\n"
                 "block 0\n0 = arg i64 0 0 0 0 0\nswitch 0 0\n"
                 "block 1\n1 = imm i64 0 0 0 0 12\nret 1\nblock 2\ntrap\n";
  AirTextProgram *p=air_text_parse(ir,strlen(ir),NULL);
  assert(p && air_text_function(p)->block[0].exit == AIR_SWITCH);
  air_text_free(p);
  puts("AIR_SWITCH_PASS");
}
