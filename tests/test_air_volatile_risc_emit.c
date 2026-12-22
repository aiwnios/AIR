#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The ELF labels below wrap AIR's machine words. The assembler cannot
 * choose access width, encode an addressing expression, or relax a branch. */
static void dump(AirFunction *f, AirTarget target, const char *name, int aot) {
  AirMachineCode mc={0};
  AirCompileError err={0};
  f->is_aot=aot;
  if (!air_compile_detailed(target,f,&mc,NULL,&err)) {
    fprintf(stderr,"%s: %s (%u)\n",name,err.message ? err.message : "compile failed",err.line);
    assert(0);
  }
  assert(mc.size && !(mc.size%(target==AIR_TARGET_S390X?2:4)));
  printf(".p2align 2\n.globl %s_%d\n.type %s_%d,@function\n%s_%d:\n",name,aot,name,aot,name,aot);
  if(target==AIR_TARGET_S390X) {
    /* Variable 2/4/6 byte instructions, already in big-endian order. */
    for(unsigned i=0;i<mc.size;++i) {
      if (!(i%16)) fputs(".byte ",stdout);
      printf("0x%02x%s",mc.bytes[i],(i%16==15||i+1==mc.size)?"\n":",");
    }
  } else for(unsigned i=0;i<mc.size;i+=4) {
    unsigned word=(unsigned)mc.bytes[i]|(unsigned)mc.bytes[i+1]<<8|
                  (unsigned)mc.bytes[i+2]<<16|(unsigned)mc.bytes[i+3]<<24;
    /* RV's deliberately illegal all-zero trap word is not a legal
     * variable-length instruction for the assembler's .insn checker. */
    printf(target==AIR_TARGET_AARCH64 ? ".inst 0x%08x\n" :
           word ? ".insn 4, 0x%08x\n" : ".word 0x%08x\n",word);
  }
  printf(".size %s_%d,.-%s_%d\n",name,aot,name,aot);
  air_machine_code_dispose(&mc);
}

enum { DIRECT, DISPLACED, INDEXED };

static void check_accesses(AirTarget target,int aot,const char *name,unsigned width,
                           int is_signed,AirType bits_type,uint64_t datum,int form) {
  unsigned n=0, addr=0;
  AirValue v[16];
  uint8_t abi[]={0,0};
  v[n++]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
  if (form==DISPLACED) {
    unsigned imm=n;
    v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)-5120};
    addr=n;
    v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=0,.b=imm};
  } else if (form==INDEXED) {
    unsigned ix=n;
    v[n++]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
    unsigned ext=n;
    v[n++]=(AirValue){.op=AIR_SEXT,.type=AIR_I64,.a=ix,.aux=4};
    unsigned shift=n;
    v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=3};
    unsigned scaled=n;
    v[n++]=(AirValue){.op=AIR_SHL,.type=AIR_U64,.a=ext,.b=shift};
    addr=n;
    v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=0,.b=scaled};
  }
  unsigned stored=n;
  v[n++]=(AirValue){.op=AIR_IMM,.type=bits_type,.imm=datum};
  int mode=(int)width|AIR_MEM_VOLATILE|(bits_type==AIR_F32||bits_type==AIR_F64?32:0);
  v[n++]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=addr,.b=stored,.aux=mode,.line=20};
  if (is_signed) mode|=16;
  v[n++]=(AirValue){.op=AIR_LOAD,.type=bits_type,.a=addr,.aux=mode,.line=21};
  unsigned read=n;
  v[n++]=(AirValue){.op=AIR_LOAD,.type=bits_type,.a=addr,.aux=mode,.line=22};
  unsigned result=read;
  if (bits_type==AIR_F32||bits_type==AIR_F64) {
    result=n;
    v[n++]=(AirValue){.op=AIR_BITCAST_F2I,.type=AIR_U64,.a=read};
  }
  AirBlock b[]={{.end=n,.exit=AIR_RET,.result=result}};
  AirFunction f={.v=v,.nv=n,.vcap=AIR_ARRAY_COUNT(v),.block=b,.nb=1,.bcap=1,
                 .argc=form==INDEXED?2:1,.param_f64=abi,.use_cfg_analysis=1};
  dump(&f,target,name,aot);
  unsigned count=0;
  for(unsigned i=0;i<f.nv;i++){
    if (!air_mem_is_volatile(&v[i])) continue;
    assert(v[i].line==(int)count+20 && (unsigned)(v[i].aux&15)==width);
    assert(v[i].op==(count==0?AIR_STORE:AIR_LOAD));
    ++count;
  }
  assert(count==3);
}

static void pure_across(AirTarget target,int aot) {
  uint8_t abi[]={0};
  AirVar slots[]={{.type=AIR_U64}};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=13},
    {.op=AIR_VSET,.type=AIR_U64,.a=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=30},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=8|AIR_MEM_VOLATILE,.line=31},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=29},
    {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=6},
  };
  AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=7}};
  AirFunction f={AIR_LITERAL(v,b),.argc=1,.param_f64=abi,.nvars=1,.vars=slots};
  dump(&f,target,"pure_across",aot);
  assert(f.v[b[0].result].op==AIR_IMM && f.v[b[0].result].imm==42);
  unsigned count=0;
  for(unsigned i=0;i<f.nv;i++)
    if(air_mem_is_volatile(&f.v[i])) assert(f.v[i].line==30+(int)count++);
  assert(count==2);
}

static void frame_accesses(AirTarget target,int aot) {
  const uint32_t hot[]={7}; /* Exercise the frame-promotion candidate path. */
  AirValue v[]={
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=19},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_IMM,.type=AIR_U64,.imm=23},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=5,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=7},
  };
  AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=8}};
  AirFunction f={AIR_LITERAL(v,b),.frame_size=8,.block_counts=hot,.use_cfg_analysis=1};
  dump(&f,target,"frame_accesses",aot);
}

/* SDIV is a potentially trapping AIR opcode. AArch64 and RV64 emit
 * target-specific division; the optimizer must not move either volatile
 * read to the other side just because those instructions do not fault on
 * a zero divisor. The runtime oracle supplies a valid divisor. */
static void trap_order(AirTarget target,int aot) {
  uint8_t abi[]={0,0};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_I64,.imm=1},
    {.op=AIR_IMM,.type=AIR_I64,.imm=84},
    {.op=AIR_LOAD,.type=AIR_I64,.a=0,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_SDIV,.type=AIR_I64,.a=2,.b=1},
    {.op=AIR_LOAD,.type=AIR_I64,.a=0,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ADD,.type=AIR_I64,.a=3,.b=5},
    {.op=AIR_ADD,.type=AIR_I64,.a=6,.b=4},
  };
  AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=7}};
  AirFunction f={AIR_LITERAL(v,b),.argc=2,.param_f64=abi};
  dump(&f,target,"trap_order",aot);
}

int main(int argc,char **argv) {
  if(argc!=2) return 2;
  AirTarget target;
  if(!strcmp(argv[1],"aarch64")) target=AIR_TARGET_AARCH64;
  else if(!strcmp(argv[1],"rv64")) target=AIR_TARGET_RV64;
  else if(!strcmp(argv[1],"s390x")) target=AIR_TARGET_S390X;
  else return 2;
  puts(".text");
  for(int mode=0;mode<2;mode++) {
    check_accesses(target,mode,"access_u8",1,0,AIR_U64,0xa9,DIRECT);
    check_accesses(target,mode,"access_s16",2,1,AIR_I64,0xffc1,DIRECT);
    check_accesses(target,mode,"access_u32",4,0,AIR_U64,0xdeadbeef,DISPLACED);
    check_accesses(target,mode,"access_u64",8,0,AIR_U64,UINT64_C(0x8765432199abcdef),INDEXED);
    check_accesses(target,mode,"access_f32",4,0,AIR_F32,UINT64_C(0xc03c0001),DIRECT);
    check_accesses(target,mode,"access_f64",8,0,AIR_F64,UINT64_C(0xc01923456789abcd),DIRECT);
    pure_across(target,mode);
    frame_accesses(target,mode);
    trap_order(target,mode);
  }
  return 0;
}
