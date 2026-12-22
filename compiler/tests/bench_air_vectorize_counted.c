/* Throughput benchmark for the opt-in counted-loop vectorizer.
 * Build with AIR_BUILD_TESTS, then run bench_air_vectorize_counted. */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_vectorize_counted.h"
#include "air/cpu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

enum { MAXV = 512, MAXB = 16, N = 1 << 20, REPS = 64 };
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
  x->f=(AirFunction){.v=x->v,.block=x->b,.vars=x->slots,.nvars=4,.argc=5,
    .param_f64=x->abi,.is_aot=1,.use_cfg_analysis=1,.loop_vectorize=1};
}
static void head(Fx*x,int reduce){
  SET(x,0,IMM(x,0));
  if(reduce)SET(x,1,IMM(x,0));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0),n=ARG(x,3),c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,3);
  seal(x,AIR_RET,reduce?GET(x,1):GET(x,0),0);
}
static void tail(Fx*x){SET(x,0,BIN(x,AIR_ADD,GET(x,0),IMM(x,1)));seal(x,AIR_JMP,0,1);}

static void build_fill(Fx*x,unsigned w){begin(x);head(x,0);unsigned i=GET(x,0),a=BIN(x,AIR_ADD,ARG(x,0),OFF(x,i,w));ST(x,a,IMM(x,0x5a),w);tail(x);assert(air_valid(&x->f));}
static void build_map(Fx*x,unsigned w){begin(x);head(x,0);unsigned i=GET(x,0),o=OFF(x,i,w);
  unsigned d=BIN(x,AIR_ADD,ARG(x,0),o),s=BIN(x,AIR_ADD,ARG(x,1),o),q=BIN(x,AIR_ADD,ARG(x,2),o);
  ST(x,d,BIN(x,AIR_XOR,LD(x,s,w),LD(x,q,w)),w);tail(x);assert(air_valid(&x->f));}
static void build_sum(Fx*x,unsigned w){begin(x);head(x,1);unsigned i=GET(x,0),a=BIN(x,AIR_ADD,ARG(x,0),OFF(x,i,w));
  SET(x,1,BIN(x,AIR_ADD,GET(x,1),LD(x,a,w)));tail(x);assert(air_valid(&x->f));}

typedef uint64_t (*Call5)(void*,void*,void*,uint64_t,uint64_t);
static void *exec_code(const AirMachineCode*c){
  void*p=mmap(NULL,c->size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);memcpy(p,c->bytes,c->size);
  __builtin___clear_cache(p,(char*)p+c->size);assert(!mprotect(p,c->size,PROT_READ|PROT_EXEC));return p;
}
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+1e-9*t.tv_nsec;}

static void bench(const char *name, const char *isa, int ssa, Fx *x, unsigned w) {
  AirMachineCode vec={0},scalar={0};
  x->f.loop_vectorize=0;x->f.use_cfg_analysis=0;x->f.x64_opt_flags=0;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&scalar));
  x->f.loop_vectorize=1;x->f.use_cfg_analysis=1;
  x->f.x64_opt_flags=ssa?AIR_X64_OPT_VECTOR_SSA:0;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&vec));
  void *pv=exec_code(&vec),*ps=exec_code(&scalar);
  void *d,*s,*q; assert(!posix_memalign(&d,64,8ull*N)&&!posix_memalign(&s,64,8ull*N)&&!posix_memalign(&q,64,8ull*N));
  memset(d,0,8ull*N);memset(s,0x33,8ull*N);memset(q,0x77,8ull*N);
  Call5 fv=(Call5)pv,fs=(Call5)ps;
  uint64_t a0=fv(d,s,q,N,0),a1=fs(d,s,q,N,0);
  assert(a0==a1);
  double ts=1e30,tv=1e30;
  for(unsigned round=0;round<5;round++){
    double t0=now(); for(unsigned r=0;r<REPS;r++)fs(d,s,q,N,0); t0=now()-t0;
    if(t0<ts)ts=t0;
    t0=now(); for(unsigned r=0;r<REPS;r++)fv(d,s,q,N,0); t0=now()-t0;
    if(t0<tv)tv=t0;
  }
  printf("%-5s %-10s vssa=%d width=%u n=%d: scalar %7.3f ms  vector %7.3f ms  %5.2fx  code %zu\n",
         isa,name,ssa,w,N,1e3*ts/REPS,1e3*tv/REPS,ts/tv,vec.size);
  free(d);free(s);free(q);
  assert(!munmap(pv,vec.size)&&!munmap(ps,scalar.size));
  air_machine_code_dispose(&vec);air_machine_code_dispose(&scalar);
}

int main(void) {
  Fx x;
  unsigned real = air_cpu_features();
  for (unsigned round = 0; round < 2; ++round) {
    int avx2 = round == 1;
    if (avx2 && !(real & AIR_CPU_AVX2)) break;
    air_cpu_features_override(avx2 ? (AIR_CPU_SSE2 | AIR_CPU_AVX | AIR_CPU_AVX2)
                                   : AIR_CPU_SSE2);
    const char *isa = avx2 ? "avx2" : "sse2";
    for (int ssa=0; ssa<2; ssa++) {
      build_fill(&x,4); bench("fill", isa, ssa, &x, 4);
      build_map(&x,4);  bench("map-xor", isa, ssa, &x, 4);
      build_sum(&x,8);  bench("sum", isa, ssa, &x, 8);
    }
  }
  air_cpu_features_override(real);
  return 0;
}
