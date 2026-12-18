/* Generate an integrated Wasm64 loop for the Node polling/stack test. */
#include "air/air.h"
#include <stdio.h>
#include <string.h>
#define V(o,x,y,i,m) {.op=AIR_##o,.type=AIR_U64,.a=x,.b=y,.imm=i,.aux=m}
int main(int argc,char **argv) {
  if(argc!=2 && argc!=3) return 1;
  AirValue v[]={
    V(ARG,0,0,0,0),V(FRAME_ADDR,0,0,-8,0),V(STORE,1,0,0,8),
    V(FRAME_ADDR,0,0,-8,0),V(LOAD,3,0,0,8),V(IMM,0,0,1,0),
    V(SUB,4,5,0,0),V(STORE,3,6,0,8),
    V(FRAME_ADDR,0,0,-8,0),V(LOAD,8,0,0,8),
  };
  AirBlock b[]={
    {.start=0,.end=3,.exit=AIR_NEXT},
    {.start=3,.end=8,.exit=AIR_JNZ,.result=6,.target=1},
    {.start=8,.end=10,.exit=AIR_RET,.result=9},
  };
  uint8_t abi[]={0};
  AirFunction f={.v=v,.nv=10,.block=b,.nb=3,.argc=1,.param_f64=abi,.frame_size=16};
  AirValue call_values[]={
    V(ARG,0,0,0,0),V(ARG,0,0,1,0),V(FRAME_ADDR,0,0,-8,0),
    V(STORE,2,1,0,8),V(CALL,0,0,0,0),V(LOAD,2,0,0,8),V(ADD,4,5,0,0),
  };
  AirBlock call_block={.start=0,.end=7,.exit=AIR_RET,.result=6};
  AirCall call={.arg_start=0,.nargs=1};
  AirCallArg arg={.val=1};
  uint8_t call_abi[]={0,0};
  if(argc==3 && !strcmp(argv[2],"call"))
    f=(AirFunction){.v=call_values,.nv=7,.block=&call_block,.nb=1,.argc=2,
         .param_f64=call_abi,.frame_size=16,.calls=&call,.ncalls=1,.call_args=&arg,.ncall_args=1};
  AirValue try_values[]={
    V(ARG,0,0,0,0),V(IMM,0,0,128,0),V(WASM_TRY,0,0,0,0),V(STORE,1,2,0,8),
    V(ARG,0,0,0,0),V(WASM_LONGJMP,4,0,0,0),V(IMM,0,0,9,0),
    V(IMM,0,0,17,0),
  };
  AirBlock try_blocks[]={
    {.start=0,.end=4,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=4,.end=7,.exit=AIR_RET,.result=6},
    {.start=7,.end=8,.exit=AIR_RET,.result=7},
  };
  if(argc==3 && !strcmp(argv[2],"try"))
    f=(AirFunction){.v=try_values,.nv=8,.block=try_blocks,.nb=3,.argc=1,.param_f64=abi};
  AirValue leaf_frame_values[]={
    V(ARG,0,0,0,0),V(ARG,0,0,1,0),V(FRAME_ADDR,0,0,-8,0),
    V(STORE,2,0,0,8),V(LOAD,2,0,0,8),V(ADD,4,1,0,0),
  };
  AirBlock leaf_frame_block={.start=0,.end=6,.exit=AIR_RET,.result=5};
  if(argc==3 && !strcmp(argv[2],"frame_leaf"))
    f=(AirFunction){.v=leaf_frame_values,.nv=6,.block=&leaf_frame_block,.nb=1,.argc=2,
         .param_f64=call_abi,.frame_size=16};
  AirValue esc_values[]={
    V(ARG,0,0,0,0),V(FRAME_ADDR,0,0,-16,0),V(IMM,0,0,8,0),
    V(ADD,1,2,0,0),V(STORE,3,0,0,8),V(LOAD,3,0,0,8),
  };
  AirBlock esc_block={.start=0,.end=6,.exit=AIR_RET,.result=5};
  if(argc==3 && !strcmp(argv[2],"frame_escape"))
    f=(AirFunction){.v=esc_values,.nv=6,.block=&esc_block,.nb=1,.argc=1,
         .param_f64=abi,.frame_size=16};
  AirMachineCode code={0};
  AirCompileError err={0};
  AirWasmJitOptions opt={.flag=48,.check=70,.yield=6};
  if (argc==3 && !strcmp(argv[2],"call")) { opt.guest_base=25; opt.suspend[0]=7; }
  if(!air_compile_wasm_jit_runtime(&f,&code,NULL,&err,&opt)) {
    fprintf(stderr,"%s\n",err.message);
    return 1;
  }
  FILE *fp=fopen(argv[1],"wb");
  if(!fp) return 1;
  int ok=fwrite(code.bytes,1,code.size,fp)==code.size;
  if(fclose(fp)) ok=0;
  air_machine_code_dispose(&code);
  return !ok;
}
