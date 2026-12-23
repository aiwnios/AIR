/* JIT-path cost of the opt-in counted-loop vectorizer.
 * The documented Monty corpus is not part of this checkout; this builds a
 * synthetic AIR corpus across shapes and widths and compiles it through the
 * same air_compile() entry the tiered JIT uses (is_aot = 0). */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_vectorize_counted.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { MAXV = 512, MAXB = 16 };
typedef struct { AirFunction f; AirValue v[MAXV]; AirBlock b[MAXB]; AirVar slots[4]; uint8_t abi[8]; } Fx;

static unsigned E(Fx*x, AirOp op, AirType t, unsigned a, unsigned b, unsigned c, int aux, uint64_t imm) {
  unsigned i=x->f.nv++; x->v[i]=(AirValue){.op=op,.type=t,.a=a,.b=b,.c=c,.aux=aux,.imm=imm}; return i;
}
static unsigned IMM(Fx*x,uint64_t n){return E(x,AIR_IMM,AIR_U64,0,0,0,0,n);}
static unsigned ARG(Fx*x,unsigned n){return E(x,AIR_ARG,AIR_U64,0,0,0,0,n);}
static unsigned GET(Fx*x,unsigned s){return E(x,AIR_VGET,AIR_U64,0,0,0,0,s);}
static unsigned SET(Fx*x,unsigned s,unsigned v){return E(x,AIR_VSET,AIR_U64,v,0,0,0,s);}
static unsigned BIN(Fx*x,AirOp op,unsigned a,unsigned b){return E(x,op,AIR_U64,a,b,0,0,0);}
static unsigned CMP(Fx*x,AirOp cc,unsigned a,unsigned b){return E(x,AIR_ICMP,AIR_BOOL,a,b,0,(int)cc,0);}
static unsigned LD(Fx*x,unsigned a,unsigned w){return E(x,AIR_LOAD,AIR_U64,a,0,0,(int)w,0);}
static unsigned ST(Fx*x,unsigned a,unsigned v,unsigned w){return E(x,AIR_STORE,AIR_U64,a,v,0,(int)w,0);}
static unsigned OFF(Fx*x,unsigned i,unsigned w){return w==1?i:BIN(x,AIR_SHL,i,IMM(x,(unsigned)__builtin_ctz(w)));}
static void seal(Fx*x,AirExit ex,unsigned r,unsigned t){unsigned k=x->f.nb++;unsigned s=k?x->b[k-1].end:0;x->b[k]=(AirBlock){s,x->f.nv,r,t,ex,0};}
static void begin(Fx*x){
  *x=(Fx){.slots={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}}};
  /* JIT path: not AOT and no CFG-analysis request, exactly like tier promotion. */
  x->f=(AirFunction){.v=x->v,.block=x->b,.vars=x->slots,.nvars=4,.argc=5,
    .param_f64=x->abi,.is_aot=0,.use_cfg_analysis=0,.loop_vectorize=1};
}
static void head(Fx*x,int reduce){
  SET(x,0,IMM(x,0)); if(reduce)SET(x,1,IMM(x,0)); seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0),n=ARG(x,3),c=CMP(x,AIR_CC_ULT,i,n); seal(x,AIR_JNZ,c,3);
  seal(x,AIR_RET,reduce?GET(x,1):GET(x,0),0);
}
static void tail(Fx*x){SET(x,0,BIN(x,AIR_ADD,GET(x,0),IMM(x,1)));seal(x,AIR_JMP,0,1);}
static void build(Fx*x,unsigned shape,unsigned w,uint64_t limit){
  begin(x); head(x,shape>=2);
  unsigned i=GET(x,0),o=OFF(x,i,w),a=BIN(x,AIR_ADD,ARG(x,0),o);
  if(shape==0) ST(x,a,IMM(x,0x5a),w);
  else if(shape==1) ST(x,a,BIN(x,AIR_XOR,LD(x,a,w),LD(x,BIN(x,AIR_ADD,ARG(x,1),o),w)),w);
  else if(shape==2) SET(x,1,BIN(x,AIR_ADD,GET(x,1),LD(x,a,w)));
  else SET(x,1,BIN(x,AIR_XOR,GET(x,1),LD(x,a,w)));
  tail(x); assert(air_valid(&x->f));
  /* Give the loop a real constant trip count for the static cost model. */
  for(unsigned k=x->b[1].start;k<x->b[1].end;k++)
    if(x->v[k].op==AIR_ARG&&x->v[k].imm==3){x->v[k].op=AIR_IMM;x->v[k].imm=limit;break;}
}

static double now(void){struct timespec t;clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t);return t.tv_sec+1e-9*t.tv_nsec;}

static double measure(int vectorize, unsigned unroll, unsigned cap,
                      size_t *bytes_out, unsigned *compiled) {
  double best=1e30; size_t bytes=0; unsigned count=0;
  for(unsigned round=0;round<5;round++){
    size_t total=0; unsigned ok=0;
    double t0=now();
    for(unsigned w=1;w<=8;w*=2)
      for(unsigned shape=0;shape<4;shape++)
        for(unsigned rep=0;rep<16;rep++){
          Fx x; build(&x,shape,w,256u+rep*64u);
          x.f.loop_vectorize=(uint8_t)vectorize;
          x.f.loop_vectorize_unroll=(uint8_t)unroll;
          x.f.loop_vectorize_max_values=(uint16_t)cap;
          AirMachineCode code={0};
          assert(air_compile(AIR_TARGET_X64_SYSV,&x.f,&code));
          total+=code.size; ok++; air_machine_code_dispose(&code);
        }
    double dt=now()-t0;
    if(dt<best)best=dt;
    bytes=total; count=ok;
  }
  *bytes_out=bytes; *compiled=count; return best;
}

int main(void){
  size_t off_bytes,on_bytes,aoff_bytes; unsigned n;
  double off=measure(0,0,0,&off_bytes,&n);
  double aoff=measure(0,0,0,&aoff_bytes,&n);
  printf("JIT corpus: %u functions (synthetic; Monty corpus absent)\n",n);
  printf("A/A control off/off: %.3f ms -> %.3f ms (%+.2f%%), code %zu -> %zu B\n",
         1e3*off,1e3*aoff,100.0*(aoff/off-1.0),off_bytes,aoff_bytes);
  printf("vectorize off              : %7.3f ms, code-cache %8zu B\n",1e3*off,off_bytes);
  struct { unsigned unroll, cap; } rows[] = {{4,4096},{2,128},{2,64},{2,56},{2,48},{1,64},{1,48},{1,40}};
  for (unsigned j=0;j<sizeof rows/sizeof *rows;j++) {
    double on=measure(1,rows[j].unroll,rows[j].cap,&on_bytes,&n);
    printf("on unroll=%u cap=%3u values: %7.3f ms (%+6.1f%%), code-cache %8zu B (%5.2fx)\n",
           rows[j].unroll,rows[j].cap,1e3*on,100.0*(on/off-1.0),on_bytes,
           (double)on_bytes/(double)off_bytes);
  }
  return 0;
}
