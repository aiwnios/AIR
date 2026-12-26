/* Explicit paired-lane proof, not an affine XOR rewrite. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "air/block_vectorize_counted.h"
#if defined(__x86_64__) && defined(__linux__)
#include <sys/mman.h>
#endif

typedef struct { AirFunction f; AirValue v[128]; AirBlock b[8]; AirVar slots[2]; uint8_t abi[3]; } Fx;
static unsigned e(Fx *x,AirOp op,AirType type,unsigned a,unsigned b,int aux,uint64_t imm) {
 unsigned i=x->f.nv++;assert(i<128);x->v[i]=(AirValue){.op=op,.type=type,.a=a,.b=b,.aux=aux,.imm=imm};return i;
}
static unsigned op(Fx *x,AirOp op,unsigned a,unsigned b){return e(x,op,AIR_U64,a,b,0,0);}
static unsigned imm(Fx*x,uint64_t k){return e(x,AIR_IMM,AIR_U64,0,0,0,k);}
static unsigned get(Fx*x){return e(x,AIR_VGET,AIR_U64,0,0,0,0);}
static unsigned arg(Fx*x,unsigned k){return e(x,AIR_ARG,AIR_U64,0,0,0,k);}
static unsigned addr(Fx*x,unsigned k,unsigned i){return op(x,AIR_ADD,arg(x,k),op(x,AIR_MUL,i,imm(x,8)));}
static unsigned ld(Fx*x,unsigned a,int aux){return e(x,AIR_LOAD,AIR_U64,a,0,aux,0);}
static void st(Fx*x,unsigned a,unsigned val){e(x,AIR_STORE,AIR_U64,a,val,8,0);}
static void block(Fx*x,AirExit exit,unsigned result,unsigned target){unsigned k=x->f.nb++; x->b[k]=(AirBlock){.start=k?x->b[k-1].end:0,.end=x->f.nv,.exit=exit,.result=result,.target=target};}
static void begin(Fx*x,int pair){memset(x,0,sizeof *x);x->slots[0].type=x->slots[1].type=AIR_U64;x->f=(AirFunction){.v=x->v,.block=x->b,.vars=x->slots,.nvars=2,.argc=3,.param_f64=x->abi,.loop_vectorize=pair?3:1,.is_aot=1,.use_cfg_analysis=1};}
static void build(Fx*x,unsigned start,unsigned n,int mul,int pair,int bad){
 begin(x,pair);e(x,AIR_VSET,AIR_U64,imm(x,start),0,0,0);block(x,AIR_NEXT,0,0);
 unsigned cmp=e(x,AIR_ICMP,AIR_BOOL,get(x),imm(x,n),AIR_CC_ULT,0);block(x,AIR_JNZ,cmp,3);
 block(x,AIR_RET,get(x),0);
 unsigned i=get(x), a=addr(x,0,i), da=addr(x,0,op(x,AIR_XOR,i,imm(x,bad==1?3:1)));
 unsigned d=ld(x,addr(x,1,i),bad==2?72:8), y=ld(x,addr(x,bad==3?0:2,i),8);
 unsigned val=y;
 if(mul){unsigned key=op(x,AIR_XOR,d,y),hi=op(x,AIR_SHR,key,imm(x,32));val=op(x,AIR_MUL,e(x,AIR_ZEXT,AIR_U64,key,0,4,0),e(x,AIR_ZEXT,AIR_U64,hi,0,4,0));}
 st(x,da,op(x,AIR_ADD,ld(x,da,8),d));
 st(x,a,op(x,AIR_ADD,ld(x,a,8),val));
 if(bad==4){unsigned extra=ld(x,addr(x,2,i),8);st(x,a,extra);}
 e(x,AIR_VSET,AIR_U64,op(x,AIR_ADD,get(x),imm(x,1)),0,0,0);
 block(x,bad==5?AIR_TRAP:AIR_JMP,0,1);assert(air_valid(&x->f));
}
static unsigned paired(const AirFunction *f){unsigned n=0;for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_V128_LANE_MEM&&((unsigned)f->v[i].aux&~AIR_LANE_ACCUMULATE)>=AIR_LANE_PAIR_ADD64)n++;return n;}
static void eligibility(void){
 Fx x;AirFunction w;
 for(int mul=0;mul<2;mul++){
  build(&x,0,64,mul,1,0);assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));assert(air_valid(&w)&&paired(&w));free(w.v);free(w.block);
  build(&x,0,64,mul,0,0);if(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2)){assert(!paired(&w));free(w.v);free(w.block);}
  build(&x,0,64,mul,1,0);
  for(unsigned k=0;k<2;k++){AirTarget t=k?AIR_TARGET_WASM64:AIR_TARGET_AARCH64;if(air_vectorize_counted_loop_features(&x.f,&w,t,k?AIR_CPU_SIMD128:AIR_CPU_ASIMD)){assert(!paired(&w));free(w.v);free(w.block);}}
  for(unsigned k=0;k<9;k++){
   unsigned start=k==0?1:0,n=k==1?0:k==2?63:64;int bad=k>=3?(int)k-2:0;
   if(bad>5)break;
   build(&x,start,n,mul,1,bad);
   if(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2)){assert(!paired(&w));free(w.v);free(w.block);}
  }
 }
}
#if defined(__x86_64__) && defined(__linux__)
typedef uint64_t(*Fn)(void*,void*,void*);
static Fn compile(AirFunction*f,AirMachineCode*m){assert(air_compile_copy(AIR_TARGET_X64_SYSV,f,m)&&m->size);void *p=mmap(NULL,m->size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(p!=MAP_FAILED);memcpy(p,m->bytes,m->size);assert(!mprotect(p,m->size,PROT_READ|PROT_EXEC));return (Fn)p;}
static uint64_t next(uint64_t *s){*s^=*s<<13;*s^=*s>>7;*s^=*s<<17;return *s;}
static void raw_op(void){
 for(unsigned mode=0;mode<2;mode++)for(unsigned aot=0;aot<2;aot++)for(unsigned vex=0;vex<2;vex++){
  if(vex&&!__builtin_cpu_supports("avx"))continue;
  Fx x;begin(&x,0);x.f.loop_vectorize=0;x.f.is_aot=aot;x.f.use_avx=vex;
  unsigned d=arg(&x,0),u=arg(&x,1),v=arg(&x,2);
  unsigned r=e(&x,AIR_V128_LANE_MEM,AIR_U64,d,u,(mode?AIR_LANE_PAIR_MUL32:AIR_LANE_PAIR_ADD64)|AIR_LANE_ACCUMULATE,8);
  x.v[r].c=v;block(&x,AIR_RET,r,0);assert(air_valid(&x.f));
  x.v[r].aux&=~AIR_LANE_ACCUMULATE;assert(!air_valid(&x.f));x.v[r].aux|=AIR_LANE_ACCUMULATE;
  x.v[r].imm=4;assert(!air_valid(&x.f));x.v[r].imm=8;
  x.v[r].op=AIR_V256_LANE_MEM;assert(!air_valid(&x.f));x.v[r].op=AIR_V128_LANE_MEM;
  AirMachineCode mc={0};assert(!air_compile_copy(AIR_TARGET_AARCH64,&x.f,&mc));
  assert(!air_compile_copy(AIR_TARGET_WASM64,&x.f,&mc));
  x.f.x64_no_sse=1;assert(!air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&mc));x.f.x64_no_sse=0;
  Fn fn=compile(&x.f,&mc);uint64_t seed=UINT64_C(0xe14b376de9a2c153);
  for(unsigned k=0;k<1024;k++){
   unsigned char got[112],want[112];for(unsigned j=0;j<sizeof got;j+=8){uint64_t q=next(&seed);memcpy(got+j,&q,8);}memcpy(want,got,sizeof got);
   unsigned da=k%24,ua=(k*7)%48,va=(k*13)%72;
   uint64_t D[2],X[2],Y[2];memcpy(D,want+da,16);memcpy(X,want+ua,16);memcpy(Y,want+va,16);
   for(unsigned j=0;j<2;j++){uint64_t key=X[j]^Y[j];D[j]+=X[j^1]+(mode?(uint64_t)(uint32_t)key*(key>>32):Y[j]);}
   memcpy(want+da,D,16);assert(fn(got+da,got+ua,got+va)==(uint64_t)(uintptr_t)(got+da));assert(!memcmp(got,want,sizeof got));
  }
  printf("raw pair mode=%u aot=%u vex=%u exact=1024\n",mode,aot,vex);
  assert(!munmap((void*)fn,mc.size));air_machine_code_dispose(&mc);
 }
}
static void run(void){
 for(unsigned aot=0;aot<2;aot++)for(unsigned mul=0;mul<2;mul++)for(unsigned trip=64;trip<=66;trip+=2){
  Fx x;AirMachineCode scalar={0},vector={0};build(&x,0,trip,mul,0,0);x.f.is_aot=aot;Fn a=compile(&x.f,&scalar);
  build(&x,0,trip,mul,1,0);x.f.is_aot=aot;Fn b=compile(&x.f,&vector);
  uint64_t seed=UINT64_C(0xb136078fca968715);
  unsigned char sa[2048],sb[2048];
  for(unsigned k=0;k<2048;k++){
   for(unsigned j=0;j<sizeof sa;j+=8){uint64_t q=next(&seed);memcpy(sa+j,&q,8);}memcpy(sb,sa,sizeof sa);
   unsigned d=0+(k%8), u=560+(k%16),v=1120+(k%16);
   switch(k%8){case 1:u=d;break;case 2:u=d+1;break;case 3:v=d+8;break;case 4:v=u;break;case 5:d=u+8;break;case 6:d=v+1;break;default:break;}
   assert(a(sa+d,sa+u,sa+v)==trip);assert(b(sb+d,sb+u,sb+v)==trip);assert(!memcmp(sa,sb,sizeof sa));
  }
  printf("pair mode=%u aot=%u trip=%u scalar=%zu vector=%zu exact=2048\n",mul,aot,trip,scalar.size,vector.size);
  assert(!munmap((void*)a,scalar.size)&&!munmap((void*)b,vector.size));air_machine_code_dispose(&scalar);air_machine_code_dispose(&vector);
 }
}
#endif
int main(void){eligibility();
#if defined(__x86_64__) && defined(__linux__)
raw_op();run();
#endif
return 0;}
