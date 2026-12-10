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
    {-3,-2,-1,0,1,2,3,4}, /* one run crossing zero */
    {-8,-4,0,1,9,16,30,55}, /* bit 63 and wrapped distances */
    {0,4,5,6,7,9,11,15}, /* masked bit test, some inputs take default */
    {INT64_MIN,INT64_MIN+1,INT64_MIN+2,0,1,2,7,8}, /* three ranges */
    {INT64_MAX-7,INT64_MAX-6,INT64_MAX-5,INT64_MAX-4,
     INT64_MAX-3,INT64_MAX-2,INT64_MAX-1,INT64_MAX}, /* high range */
    {0,1,2,3,4,5,6,7}, /* proven single range */
    {-8,-4,0,1,9,16,30,55}, /* empty aliases of one case body */
    {0,1,2,3,4,5,6,7}, /* explicit default entry between two ranges */
  };
  AirValue v[12]={{.op=AIR_ARG,.type=AIR_I64}};
  AirBlock b[10]={{.start=0,.end=1,.exit=AIR_SWITCH}};
  unsigned input_mask = mode == 6 ? 15 : (mode == 1 || mode == 9) ? 7 : 0;
  if (input_mask) {
    v[1] = (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=input_mask};
    v[2] = (AirValue){.op=AIR_AND,.type=AIR_I64,.a=0,.b=1};
    b[0].end=3; b[0].result=2;
  }
  unsigned nv=b[0].end;
  AirSwitchCase cases[8];
  for (unsigned i=0;i<8;i++) {
    unsigned dst = mode == 7 ? i < 3 ? 1 : i < 6 ? 6 : 8 : mode >= 4 ? 1 : i+1;
    if (mode == 10) dst = i+1;
    if (mode == 11 && i==3) dst = 9;
    cases[i]=(AirSwitchCase){(uint64_t)keys[mode][i],dst};
  }
  for (unsigned k=1;k<LENGTH(b);k++) {
    if (mode == 10 && k>1 && k<9) {
      b[k]=(AirBlock){.start=nv,.end=nv,.exit=AIR_JMP,.target=1};
      continue;
    }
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
  if (mode < 4) {
    assert(!!p.span==(mode!=2));
    if (p.span) assert(p.guarded==(mode!=1));
  }
  AirSwitchCompact compact;
  AirSwitchKind kind=air_switch_compact(&f,b,&compact);
  assert(kind==(mode<4 ? AIR_SWITCH_GENERAL :
                (mode==5 || mode==6 || mode==10) ? AIR_SWITCH_BITS : AIR_SWITCH_RUNS));
  if (kind!=AIR_SWITCH_GENERAL)
    assert(compact.guarded==(mode!=6 && mode!=9));
  if (mode==5) assert(compact.mask >> 63 && compact.runs[0].last==55);
  if (mode==7) assert(compact.nruns==3);
  if (mode==10) assert(compact.runs[0].target==1);
  if (mode==11) assert(compact.nruns==2);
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
                       i<64 ? (uint64_t)keys[mode][(i-40)%8] + (i-40)/8 - 1 : random;
        if (i==64) input=UINT64_C(1)<<32;
        if (i==65) input=56;
        if (i==66) input=(uint64_t)-72;
        uint64_t bits=input_mask?input&input_mask:input, expected=9;
        for (unsigned j=0;j<LENGTH(cases);j++) if (bits==cases[j].key) expected=mode==10?1:cases[j].block;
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
  for (int mode=0;mode<12;mode++) dispatch(mode);
  const char *ir="air 3\nfn f i64 i64\nswitchcase -1 1\nswitchmap 0 1 2\n"
                 "block 0\n0 = arg i64 0 0 0 0 0\nswitch 0 0\n"
                 "block 1\n1 = imm i64 0 0 0 0 12\nret 1\nblock 2\ntrap\n";
  AirTextProgram *p=air_text_parse(ir,strlen(ir),NULL);
  assert(p && air_text_function(p)->block[0].exit == AIR_SWITCH);
  air_text_free(p);
  puts("AIR_SWITCH_PASS");
}
