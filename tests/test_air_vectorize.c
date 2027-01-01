#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_vectorize.h"
#include <assert.h>
#include <stdio.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

enum { FRAME = 128 };
typedef struct {
  AirFunction f;
  AirValue v[96];
  AirBlock b[6];
  AirVar slots[3];
  uint8_t abi[3];
} Fixture;

static unsigned emit(Fixture *x, AirOp op, AirType t, unsigned a, unsigned b,
                     int aux, uint64_t imm) {
  unsigned i=x->f.nv++;
  x->v[i]=(AirValue){.op=op,.type=t,.a=a,.b=b,.aux=aux,.imm=imm};
  return i;
}
#define W(op,a,b,aux,imm) emit(x,AIR_##op,AIR_U64,a,b,aux,imm)
#define ARG(n) W(ARG,0,0,0,n)
#define IMM(n) W(IMM,0,0,0,n)
#define FRAME_ADDR(n) W(FRAME_ADDR,0,0,0,(uint64_t)(n))
#define SET(slot,v) W(VSET,v,0,0,slot)
#define GET(slot) W(VGET,0,0,0,slot)
#define BIN(op,a,b) W(op,a,b,0,0)

static void seal(Fixture *x, AirExit exit, unsigned result, unsigned target) {
  unsigned k=x->f.nb++;
  unsigned start=k?x->b[k-1].end:0;
  x->b[k]=(AirBlock){start,x->f.nv,result,target,exit,0};
}

static void fixture(Fixture *x, unsigned width, AirOp op, int dst, int lhs, int rhs,
                    unsigned upper, int dynamic, int reverse) {
  *x=(Fixture){.slots={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}}};
  x->f=(AirFunction){.v=x->v,.block=x->b,.vars=x->slots,.nvars=3,
    .argc=3,.param_f64=x->abi,.frame_size=FRAME,.is_aot=1,.use_cfg_analysis=1};
  /* Load exactly the initialized frame from caller memory, even when count=0.
   * The matched loop uses only the bounded local data. */
  unsigned in=ARG(0), out=ARG(1), len=ARG(2), p=FRAME_ADDR(-FRAME);
  SET(2,out);
  W(MEMORY,p,in,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),FRAME);
  SET(0,IMM(0));
  unsigned n=IMM(upper);
  if (dynamic) n=BIN(AND,len,n);
  SET(1,n);
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(0), cap=GET(1);
  unsigned cmp=emit(x,AIR_ICMP,reverse?AIR_I64:AIR_BOOL,i,cap,reverse?AIR_CC_SGE:AIR_CC_ULT,0);
  seal(x,AIR_JNZ,cmp,3);

  for (unsigned j=0;j<2;j++) {
    if (j==!!reverse) {
      unsigned out=GET(2), from=FRAME_ADDR(-FRAME);
      W(MEMORY,out,from,air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0),FRAME);
      seal(x,AIR_RET,GET(0),0);
      continue;
    }
    i=GET(0);
    unsigned off=width==1?i:BIN(SHL,i,IMM((unsigned)__builtin_ctz(width)));
    unsigned a=BIN(ADD,FRAME_ADDR(lhs),off), b=BIN(ADD,off,FRAME_ADDR(rhs));
    unsigned l=W(LOAD,a,0,(int)width,0), r=W(LOAD,b,0,(int)width|16,0);
    unsigned value=emit(x,op,AIR_U64,l,r,0,0), d=BIN(ADD,FRAME_ADDR(dst),off);
    W(STORE,d,value,(int)width,0);
    SET(0,BIN(ADD,i,IMM(1)));
    seal(x,AIR_JMP,0,1);
  }
  assert(air_valid(&x->f));
}

static int transformed(const Fixture *x) {
  AirFunction w={0};
  if (!air_vectorize_frame_copy(&x->f,&w)) return 0;
  unsigned v=0;
  for (unsigned i=0;i<w.nv;i++) v+=w.v[i].op==AIR_V128_BIN_MEM;
  assert(v==1 && (w.nb==x->f.nb+2 || w.nb==x->f.nb) && air_valid(&w) && w.vars==x->f.vars);
  free(w.v); free(w.block);
  return 1;
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
static void *exec_code(const AirMachineCode *c) {
  void *p=mmap(NULL,c->size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,c->bytes,c->size);
  __builtin___clear_cache(p,(char *)p+c->size);
  assert(!mprotect(p,c->size,PROT_READ|PROT_EXEC));
  return p;
}
#if defined(__x86_64__)
typedef uint64_t (__attribute__((ms_abi)) *CallWin)(const void *,void *,uint64_t);
#endif
typedef uint64_t (*Call)(const void *,void *,uint64_t);
static uint64_t invoke(AirTarget t, void *p, const void *in, void *out, uint64_t n) {
#if defined(__x86_64__)
  if (t==AIR_TARGET_X64_WIN64) return ((CallWin)p)(in,out,n);
#else
  (void)t;
#endif
  return ((Call)p)(in,out,n);
}

static void differential(Fixture *x, AirTarget t, unsigned width, AirOp op,
                         int dst, int lhs, int rhs, unsigned mask, int dynamic) {
  AirMachineCode vec={0}, scalar={0};
  assert(air_compile_copy(t,&x->f,&vec));
  int eligible=transformed(x);
  x->f.use_cfg_analysis=0;
  assert(air_compile_copy(t,&x->f,&scalar));
  x->f.use_cfg_analysis=1;
  if (eligible) assert(vec.size!=scalar.size || memcmp(vec.bytes,scalar.bytes,vec.size));
  else assert(vec.size==scalar.size && !memcmp(vec.bytes,scalar.bytes,vec.size));
  void *v=exec_code(&vec), *s=exec_code(&scalar);
  uint64_t seed=4421;
  for (unsigned test=0;test<256;test++) {
    uint64_t count=dynamic ? test&mask : mask;
    unsigned char input[FRAME], want[FRAME], got[FRAME], other[FRAME];
    for (unsigned i=0;i<FRAME;i++) {
      seed=seed*UINT64_C(6364136223846793005)+1;
      input[i]=(unsigned char)(seed>>56);
    }
    memcpy(want,input,FRAME);
    unsigned d=FRAME+dst, a=FRAME+lhs, b=FRAME+rhs;
    for (unsigned i=0;i<count*width;i+=width) {
      unsigned char unit[8];
      for (unsigned j=0;j<width;j++) {
        unsigned u=want[a+i+j], z=want[b+i+j];
        unit[j]=(unsigned char)(op==AIR_XOR?u^z:op==AIR_AND?u&z:u|z);
      }
      memcpy(want+d+i,unit,width);
    }
    assert(invoke(t,v,input,got,test)==count);
    assert(invoke(t,s,input,other,test)==count);
    assert(!memcmp(want,got,FRAME) && !memcmp(want,other,FRAME));
  }
  assert(!munmap(v,vec.size) && !munmap(s,scalar.size));
  air_machine_code_dispose(&vec); air_machine_code_dispose(&scalar);
}
#endif

int main(void) {
  Fixture x;
  const AirOp ops[]={AIR_AND,AIR_OR,AIR_XOR};
  for (unsigned width=1;width<=8;width*=2)
    for (unsigned i=0;i<3;i++)
      for (unsigned which=0;which<5;which++) {
        int d=-128,a=which==1?d:which==2?d+(int)width:-86,b=-42;
        unsigned limit=(which==3?32:which==4?29:31)/width;
        int dynamic=which<3;
        fixture(&x,width,ops[i],d,a,b,limit,dynamic,(int)(which&1));
        assert(transformed(&x)==(which!=2));
#if defined(__linux__) && defined(__x86_64__)
        differential(&x,AIR_TARGET_X64_SYSV,width,ops[i],d,a,b,limit,dynamic);
        differential(&x,AIR_TARGET_X64_WIN64,width,ops[i],d,a,b,limit,dynamic);
#elif defined(__linux__) && defined(__aarch64__)
        differential(&x,AIR_TARGET_AARCH64,width,ops[i],d,a,b,limit,dynamic);
#endif
      }
  fixture(&x,1,AIR_XOR,-128,-86,-42,15,0,0); assert(!transformed(&x)); /* too short */
  fixture(&x,1,AIR_XOR,-128,-86,-16,31,0,0); assert(!transformed(&x)); /* outside frame */
  fixture(&x,1,AIR_XOR,-128,-86,-42,31,1,0); x.b[2].exit=AIR_JMP; x.b[2].target=3;
  assert(air_valid(&x.f) && !transformed(&x)); /* second loop-body entry */
  fixture(&x,1,AIR_XOR,-128,-86,-42,31,1,0); x.v[air_vec_find_set(&x.f,0,0)].imm=2;
  assert(air_valid(&x.f) && !transformed(&x)); /* nonzero initial induction */
  fixture(&x,1,AIR_XOR,-128,-86,-42,31,1,0); x.v[air_vec_find_set(&x.f,0,1)].op=AIR_ADD;
  assert(air_valid(&x.f) && !transformed(&x)); /* no proven bound */
  fixture(&x,1,AIR_XOR,-128,-86,-42,31,1,0); x.v[5].op=AIR_BOUNDS_CHECK;
  assert(air_valid(&x.f) && !transformed(&x)); /* instrumented memory */
  fixture(&x,1,AIR_XOR,-128,-86,-42,31,1,0);
  for (unsigned i=x.b[3].start;i<x.b[3].end;i++)
    if (x.v[i].op==AIR_FRAME_ADDR) { x.v[i].op=AIR_VGET; x.v[i].imm=2; break; }
  assert(air_valid(&x.f) && !transformed(&x)); /* Unknown source region. */
  puts("frame loop vectorization passed");
}
