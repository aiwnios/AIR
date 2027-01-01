/* Differential tests for the opt-in counted-loop vectorizer. */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_vectorize_counted.h"
#include "air/cpu.h"
#include "air/cross_source.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

enum { MAXV = 512, MAXB = 16, NMAX = 1024, GBUF = 8192 };

typedef struct {
  AirFunction f;
  AirValue v[MAXV];
  AirBlock b[MAXB];
  AirVar slots[4];
  uint8_t abi[8];
} Fx;

static unsigned E(Fx *x, AirOp op, AirType t, unsigned a, unsigned b, unsigned c,
                  int aux, uint64_t imm) {
  unsigned i = x->f.nv++;
  assert(i < MAXV);
  x->v[i] = (AirValue){.op=op,.type=t,.a=a,.b=b,.c=c,.aux=aux,.imm=imm};
  return i;
}
static unsigned IMM(Fx *x, uint64_t n) { return E(x,AIR_IMM,AIR_U64,0,0,0,0,n); }
static unsigned ARG(Fx *x, unsigned n) { return E(x,AIR_ARG,AIR_U64,0,0,0,0,n); }
static unsigned GET(Fx *x, unsigned s) { return E(x,AIR_VGET,AIR_U64,0,0,0,0,s); }
static unsigned SET(Fx *x, unsigned s, unsigned v) { return E(x,AIR_VSET,AIR_U64,v,0,0,0,s); }
static unsigned BIN(Fx *x, AirOp op, unsigned a, unsigned b) { return E(x,op,AIR_U64,a,b,0,0,0); }
static unsigned CMP(Fx *x, AirOp cc, unsigned a, unsigned b) { return E(x,AIR_ICMP,AIR_BOOL,a,b,0,(int)cc,0); }
static unsigned SEL(Fx *x, unsigned c, unsigned a, unsigned b) { return E(x,AIR_SELECT,AIR_U64,c,a,b,0,0); }
static unsigned LD(Fx *x, unsigned a, unsigned w, int sign) { return E(x,AIR_LOAD,AIR_U64,a,0,0,(int)w|(sign?16:0),0); }
static unsigned ST(Fx *x, unsigned a, unsigned v, unsigned w) { return E(x,AIR_STORE,AIR_U64,a,v,0,(int)w,0); }
static unsigned ADDR(Fx *x, unsigned base, unsigned off) { return BIN(x,AIR_ADD,base,off); }
static unsigned OFF(Fx *x, unsigned i, unsigned w) {
  if (w == 1) return i;
  return BIN(x,AIR_SHL,i,IMM(x,(unsigned)__builtin_ctz(w)));
}

static void seal(Fx *x, AirExit ex, unsigned result, unsigned target) {
  unsigned k = x->f.nb++;
  assert(k < MAXB);
  unsigned start = k ? x->b[k-1].end : 0;
  x->b[k] = (AirBlock){start,x->f.nv,result,target,ex,0};
}

static void begin(Fx *x, int vectorize) {
  *x = (Fx){.slots={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}}};
  x->f = (AirFunction){.v=x->v,.block=x->b,.vars=x->slots,.nvars=4,
    .argc=5,.param_f64=x->abi,.frame_size=0,.is_aot=1,
    .use_cfg_analysis=1,.loop_vectorize=(uint8_t)(vectorize!=0),
    .march_explicit=1,.target_features=AIR_FEATURE_AVX2|AIR_FEATURE_SSE4_1};
}

/* An explicit AOT ISA promise and permission to use AVX encodings are
 * separate fields. Tests choosing an AVX target must set both; callers
 * executing such code below are guarded by the actual host capabilities. */
static void test_x64_features(Fx *x, uint32_t features) {
  x->f.target_features=features;
  x->f.use_avx=(features&(AIR_FEATURE_AVX2|AIR_FEATURE_FMA3|AIR_FEATURE_AVX512F))!=0;
}

/* Fixed CFG: 0 preheader, 1 header, 2 exit, 3 body. Header runs while i<n
 * (n is ARG(3)); the exit returns the index for map/fill or the accumulator
 * (slot 1, initialized from ARG(4)) for reductions. */
static void entry_blocks(Fx *x, int reduce) {
  SET(x,0,IMM(x,0));
  if (reduce) SET(x,1,ARG(x,4));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0), n=ARG(x,3), c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,3);
  seal(x,AIR_RET,reduce?GET(x,1):GET(x,0),0);
}

static void body_end(Fx *x) {
  SET(x,0,BIN(x,AIR_ADD,GET(x,0),IMM(x,1)));
  seal(x,AIR_JMP,0,1);
}

static void build_fill(Fx *x, unsigned w, int value_is_arg, uint64_t imm) {
  begin(x,1);
  entry_blocks(x,0);
  unsigned i=GET(x,0), off=OFF(x,i,w), a=ADDR(x,ARG(x,0),off);
  unsigned val = value_is_arg ? ARG(x,4) : IMM(x,imm);
  ST(x,a,val,w);
  body_end(x);
  assert(air_valid(&x->f));
}

/* map: dst op= src (dst_same) or dst = src OP other (or src OP imm). */
/* In-place signed map: dst and lhs are the same root, so the overlap guard
 * has nothing to reject and only the signed-limit check protects the body. */
static void build_signed_wrapped_map(Fx *x, unsigned w) {
  begin(x,1);
  SET(x,0,IMM(x,0));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0), n=ARG(x,3);
  unsigned rel=CMP(x,AIR_CC_SLT,i,n), z=IMM(x,0);
  unsigned j=E(x,AIR_ICMP,AIR_BOOL,rel,z,0,AIR_CC_NE,0);
  seal(x,AIR_JNZ,j,3);
  seal(x,AIR_RET,GET(x,0),0);
  i=GET(x,0);
  unsigned off=OFF(x,i,w), addr=ADDR(x,ARG(x,0),off);
  unsigned v1=LD(x,addr,w,0), v2=LD(x,addr,w,0), add=BIN(x,AIR_ADD,v1,v2);
  ST(x,addr,add,w);
  SET(x,0,BIN(x,AIR_ADD,i,IMM(x,1)));
  seal(x,AIR_JMP,0,1);
  assert(air_valid(&x->f));
}

/* Signed count header wrapped in the zero test the C frontend emits. The
 * guard must look through the wrapper to know the limit is signed. */
static void build_signed_wrapped_fill(Fx *x, unsigned w, int width32) {
  begin(x,1);
  SET(x,0,IMM(x,0));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0), n=ARG(x,3);
  if (width32) n=E(x,AIR_SEXT,AIR_U64,n,0,0,4,0);
  unsigned rel=CMP(x,AIR_CC_SLT,i,n), z=IMM(x,0);
  unsigned j=E(x,AIR_ICMP,AIR_BOOL,rel,z,0,AIR_CC_NE,0);
  seal(x,AIR_JNZ,j,3);
  seal(x,AIR_RET,GET(x,0),0);
  i=GET(x,0);
  unsigned off=OFF(x,i,w), addr=ADDR(x,ARG(x,0),off);
  ST(x,addr,IMM(x,42),w);
  SET(x,0,BIN(x,AIR_ADD,i,IMM(x,1)));
  seal(x,AIR_JMP,0,1);
  assert(air_valid(&x->f));
}

static void build_map(Fx *x, unsigned w, AirOp op, int dst_same, int rhs_imm) {
  begin(x,1);
  entry_blocks(x,0);
  unsigned i=GET(x,0), off=OFF(x,i,w);
  unsigned dst=ADDR(x,ARG(x,0),off);
  unsigned src=ADDR(x,ARG(x,1),off);
  unsigned val;
  if (dst_same) {
    val = BIN(x,op,LD(x,src,w,0),LD(x,src,w,0));
  } else if (rhs_imm) {
    val = BIN(x,op,LD(x,src,w,0),IMM(x,w+3));
  } else {
    unsigned other=ADDR(x,ARG(x,2),off);
    val = BIN(x,op,LD(x,src,w,0),LD(x,other,w,0));
  }
  ST(x,dst,val,w);
  body_end(x);
  assert(air_valid(&x->f));
}

static void build_map_signed(Fx *x, unsigned w, AirOp op) {
  begin(x,1);
  entry_blocks(x,0);
  unsigned i=GET(x,0), off=OFF(x,i,w);
  unsigned dst=ADDR(x,ARG(x,0),off), src=ADDR(x,ARG(x,1),off);
  ST(x,dst,BIN(x,op,LD(x,src,w,1),IMM(x,w+3)),w);
  body_end(x);
  assert(air_valid(&x->f));
}

/* Dot product: acc64 += (a16[i] & mask) * (b16[i] & mask). */
static void build_madd(Fx *x, int masked, uint64_t mask) {
  begin(x,1);
  entry_blocks(x,1);
  unsigned i=GET(x,0), off=OFF(x,i,2);
  unsigned a=ADDR(x,ARG(x,0),off), b=ADDR(x,ARG(x,1),off);
  unsigned va=LD(x,a,2,0), vb=LD(x,b,2,0);
  if (masked) {
    va=BIN(x,AIR_AND,va,IMM(x,mask));
    vb=BIN(x,AIR_AND,vb,IMM(x,mask));
  }
  unsigned prod=BIN(x,AIR_MUL,va,vb);
  SET(x,1,BIN(x,AIR_ADD,GET(x,1),prod));
  body_end(x);
  assert(air_valid(&x->f));
}

/* kind: 0 xor, 1 add, 2 min, 3 max. */
static void build_reduce(Fx *x, unsigned w, int sign, int kind) {
  begin(x,1);
  entry_blocks(x,1);
  unsigned i=GET(x,0), off=OFF(x,i,w), a=ADDR(x,ARG(x,0),off);
  unsigned v=LD(x,a,w,sign), acc=GET(x,1), r;
  if (kind==0) r=BIN(x,AIR_XOR,acc,v);
  else if (kind==1) r=BIN(x,AIR_ADD,acc,v);
  else {
    AirOp cc = kind==2 ? (sign?AIR_CC_SLT:AIR_CC_ULT)
                       : (sign?AIR_CC_SGT:AIR_CC_UGT);
    r=SEL(x,CMP(x,cc,v,acc),v,acc);
  }
  SET(x,1,r);
  body_end(x);
  assert(air_valid(&x->f));
}

/* Mirror the AIR the C23 frontend emits for a simple counted loop:
 * rotated CFG (entry -> header -> body -> latch -> header) with the
 * induction, limit and values living in AirVar slots wrapped in sexts. */
static void build_rotated_fill(Fx *x, unsigned width) {
  begin(x,1);
  unsigned a=ARG(x,0), n=ARG(x,1), k=ARG(x,2), zero=IMM(x,0);
  SET(x,0,a);
  SET(x,1,E(x,AIR_SEXT,AIR_U64,n,0,0,4,0));
  SET(x,2,E(x,AIR_SEXT,AIR_U64,k,0,0,4,0));
  SET(x,3,E(x,AIR_SEXT,AIR_U64,E(x,AIR_SEXT,AIR_U64,zero,0,0,4,0),0,0,4,0));
  seal(x,AIR_JMP,0,2);
  /* body (block 1) */
  unsigned i=GET(x,3), off=BIN(x,AIR_MUL,i,IMM(x,width));
  unsigned addr=ADDR(x,GET(x,0),off);
  unsigned val=E(x,AIR_SEXT,AIR_U64,GET(x,2),0,0,4,0);
  ST(x,addr,val,width);
  seal(x,AIR_JMP,0,4);
  /* header/test (block 2) */
  unsigned ci=GET(x,3), cn=GET(x,1), cext=E(x,AIR_SEXT,AIR_U64,cn,0,0,4,0);
  unsigned rel=CMP(x,AIR_CC_SLT,ci,cext), z=IMM(x,0);
  unsigned j=E(x,AIR_ICMP,AIR_BOOL,rel,z,0,AIR_CC_NE,0);
  seal(x,AIR_JNZ,j,1);
  /* exit (block 3) */
  seal(x,AIR_RET,IMM(x,0),0);
  /* latch (block 4) */
  unsigned one=IMM(x,1), s1=E(x,AIR_SEXT,AIR_U64,one,0,0,4,0);
  unsigned add=BIN(x,AIR_ADD,GET(x,3),s1);
  unsigned s2=E(x,AIR_SEXT,AIR_U64,add,0,0,4,0);
  SET(x,3,E(x,AIR_SEXT,AIR_U64,s2,0,0,4,0));
  seal(x,AIR_JMP,0,2);
  assert(air_valid(&x->f));
}

static int widened_on(const Fx *x, AirTarget t, AirFunction *w) {
  if (!air_vectorize_counted_loop(&x->f,w,t)) return 0;
  unsigned vec=0;
  for (unsigned i=0;i<w->nv;i++)
    vec += w->v[i].op==AIR_V128_BIN_MEM || w->v[i].op==AIR_V128_LANE_MEM ||
           w->v[i].op==AIR_V256_LANE_MEM || w->v[i].op==AIR_V128_LANE_RR ||
           w->v[i].op==AIR_V128_STORE || w->v[i].op==AIR_X64_V128_CMP ||
           w->v[i].op==AIR_X64_V128_MOVEMASK || w->v[i].op==AIR_X64_V256_CMP ||
           w->v[i].op==AIR_X64_V256_MOVEMASK;
  assert(vec && air_valid(w) && w->vars==x->f.vars);
  free(w->v); free(w->block);
  *w=(AirFunction){0};
  return 1;
}

/* Compile one fixture with the pass forced to a feature mask and report
 * whether a 256-bit op appeared. Does not execute the result. */
static int wide_compiles(Fx *x, unsigned features) {
  AirFunction w={0};
  if (!air_vectorize_counted_loop_features(&x->f,&w,AIR_TARGET_X64_SYSV,features)) return 0;
  unsigned v256=0;
  for (unsigned i=0;i<w.nv;i++)
    v256 += w.v[i].op==AIR_V256_LANE_MEM ||
            ((w.v[i].op==AIR_V128_LOAD || w.v[i].op==AIR_V128_STORE ||
              w.v[i].op==AIR_V128_LANE_RR) && air_val_vec_bytes(&w.v[i])==32u);
  assert(air_valid(&w));
  free(w.v); free(w.block);
  AirMachineCode code={0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&code));
  air_machine_code_dispose(&code);
  return v256!=0;
}

static int widened(const Fx *x, AirFunction *w) {
  return widened_on(x, AIR_TARGET_X64_SYSV, w);
}

static unsigned count_vec_ops(const AirFunction *w) {
  unsigned n = 0;
  for (unsigned i = 0; i < w->nv; ++i)
    n += w->v[i].op == AIR_V128_BIN_MEM || w->v[i].op == AIR_V128_LANE_MEM ||
         w->v[i].op == AIR_V256_LANE_MEM || w->v[i].op == AIR_V128_LANE_RR ||
         w->v[i].op == AIR_V128_STORE || w->v[i].op == AIR_X64_V128_CMP ||
         w->v[i].op == AIR_X64_V128_MOVEMASK || w->v[i].op == AIR_X64_V256_CMP ||
         w->v[i].op == AIR_X64_V256_MOVEMASK;
  return n;
}

static void set_limit_imm(Fx *x, uint64_t n) {
  for (unsigned k=x->b[1].start;k<x->b[1].end;k++)
    if (x->v[k].op==AIR_ARG && x->v[k].imm==3) {
      x->v[k].op=AIR_IMM; x->v[k].imm=n; return;
    }
  assert(0);
}

#if defined(__linux__) && defined(__x86_64__)
typedef uint64_t (*Call5)(void *, void *, void *, uint64_t, uint64_t);
typedef uint64_t (*CallMix)(void *, uint64_t, uint64_t, uint64_t, uint64_t);

static void *exec_code(const AirMachineCode *c) {
  void *p=mmap(NULL,c->size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,c->bytes,c->size);
  __builtin___clear_cache(p,(char *)p+c->size);
  assert(!mprotect(p,c->size,PROT_READ|PROT_EXEC));
  return p;
}

/* The generic SSE2 lane-lowering fallback must snapshot input values before
 * storing, including unaligned and overlapping 16-byte regions. */
static void direct_sse2_mul32(void) {
  Fx x; begin(&x,0);
  x.f.target_features=0;
  unsigned dst=ARG(&x,0), a=ARG(&x,1), b=ARG(&x,2);
  unsigned result=E(&x,AIR_V128_LANE_MEM,AIR_U64,dst,a,b,AIR_LANE_MUL,4);
  seal(&x,AIR_RET,result,0);
  AirMachineCode code={0};
  assert(air_valid(&x.f));
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&code));
  void *entry=exec_code(&code);
  Call5 call=(Call5)entry;
  uint32_t rng=12345;
  uint8_t want[128],got[128];
  for (unsigned trial=0;trial<1024;++trial) {
    for (unsigned i=0;i<sizeof(got);++i) {
      rng=rng*1664525u+1013904223u;
      got[i]=want[i]=(uint8_t)(rng>>24);
    }
    unsigned lhs=trial%32, rhs=(trial/4)%32, out=(trial/7)%32;
    if (trial&1) rhs+=48;
    if (trial&2) out+=48;
    uint32_t av[4],bv[4],rv[4];
    memcpy(av,want+lhs,16); memcpy(bv,want+rhs,16);
    for (unsigned k=0;k<4;++k) rv[k]=av[k]*bv[k];
    memcpy(want+out,rv,16);
    assert(call(got+out,got+lhs,got+rhs,0,0)==(uintptr_t)(got+out));
    assert(!memcmp(want,got,sizeof(got)));
  }
  assert(!munmap(entry,code.size));
  air_machine_code_dispose(&code);
}

/* Distinct base IDs may name one restrict allocation. A scalar alias
 * proof about their base bytes cannot discharge the loop's span guard. */
static void direct_same_restrict_root(void) {
  Fx x; begin(&x,1);
  static uint8_t restrict_args[5]={1,0,0,0,0};
  x.f.param_restrict=restrict_args;
  test_x64_features(&x,0);
  entry_blocks(&x,0);
  unsigned i=GET(&x,0), off=OFF(&x,i,4);
  unsigned srcbase=ARG(&x,0), dstbase=ADDR(&x,ARG(&x,0),IMM(&x,4));
  unsigned src=ADDR(&x,srcbase,off), dst=ADDR(&x,dstbase,off);
  ST(&x,dst,BIN(&x,AIR_ADD,LD(&x,src,4,0),IMM(&x,1)),4);
  body_end(&x);
  assert(air_valid(&x.f));
  AirAaFacts aa={0};
  assert(air_aa_facts_build(&x.f,&aa));
  assert(air_aa_facts_root(&aa,srcbase) &&
         air_aa_facts_root(&aa,srcbase)==air_aa_facts_root(&aa,dstbase) &&
         air_aa_facts_offset(&aa,dstbase)-air_aa_facts_offset(&aa,srcbase)==4);
  air_aa_facts_dispose(&aa);
  AirFunction w={0};
  /* Keep the VPlan eligible; only its runtime interval proof changes. */
  assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
  assert(air_valid(&w) && count_vec_ops(&w));
  w.loop_vectorize=0; w.use_cfg_analysis=0;
  AirMachineCode mc={0}; assert(air_compile_copy(AIR_TARGET_X64_SYSV,&w,&mc));
  void *pv=exec_code(&mc);
  const uint64_t ns[]={0,1,3,4,15,16,17,31,32,63,64,65};
  for (unsigned k=0;k<sizeof ns/sizeof *ns;++k) {
    uint32_t buf[100], want[100];
    for (unsigned j=0;j<100;++j) buf[j]=want[j]=100+j*7;
    for (unsigned j=0;j<ns[k];++j) want[j+1]=want[j]+1;
    assert(((Call5)pv)(buf,NULL,NULL,ns[k],0)==ns[k]);
    assert(!memcmp(buf,want,sizeof buf));
  }
  assert(!munmap(pv,mc.size));
  air_machine_code_dispose(&mc);
  air_vectorize_dispose(&x.f,&w);
}

/* A 32-bit modular producer remains 32-bit inside a constant bound.
 * The old evaluator widened the wrapping add before a shift and proved a
 * 17-iteration vector trip for a scalar loop with only one iteration. */
static void direct_typed_constant_bound(void) {
  for (unsigned extra=0;extra<=32;extra+=32) {
    Fx x; begin(&x,1); test_x64_features(&x,0);
    SET(&x,0,IMM(&x,0)); seal(&x,AIR_NEXT,0,0);
    unsigned i=GET(&x,0);
    unsigned max=E(&x,AIR_IMM,AIR_U32,0,0,0,0,UINT32_MAX);
    unsigned one=E(&x,AIR_IMM,AIR_U32,0,0,0,0,1);
    unsigned sum=E(&x,AIR_ADD,AIR_U32,max,one,0,0,0);
    unsigned count=E(&x,AIR_IMM,AIR_U32,0,0,0,0,28);
    unsigned shift=E(&x,AIR_SHR,AIR_U32,sum,count,0,0,0);
    unsigned u=E(&x,AIR_IMM,AIR_U32,0,0,0,0,extra);
    unsigned adjust=E(&x,AIR_ADD,AIR_U32,shift,u,0,0,0);
    unsigned lim=E(&x,AIR_ZEXT,AIR_U64,adjust,0,0,4,0);
    seal(&x,AIR_JNZ,CMP(&x,AIR_CC_ULE,i,lim),3);
    seal(&x,AIR_RET,GET(&x,0),0);
    i=GET(&x,0);
    ST(&x,ADDR(&x,ARG(&x,0),OFF(&x,i,4)),IMM(&x,42),4);
    body_end(&x);
    uint64_t folded;
    assert(air_valid(&x.f) && air_cv_const(&x.f,lim,&folded) && folded==extra);
    AirFunction w={0};
    int accepted=air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2);
    assert(accepted==(extra!=0));
    AirFunction *chosen=accepted?&w:&x.f;
    assert(air_valid(chosen));
    chosen->loop_vectorize=0; chosen->use_cfg_analysis=0;
    AirMachineCode mc={0}; assert(air_compile_copy(AIR_TARGET_X64_SYSV,chosen,&mc));
    void *pv=exec_code(&mc);
    uint32_t buf[128]={0};
    assert(((Call5)pv)(buf,NULL,NULL,0,0)==extra+1);
    for (unsigned j=0;j<128;++j) assert(buf[j]==(j<=extra?42u:0u));
    assert(!munmap(pv,mc.size)); air_machine_code_dispose(&mc);
    if (accepted) air_vectorize_dispose(&x.f,&w);
  }
  /* Conversion and typed-shift checks independent of plan profitability. */
  Fx x; begin(&x,0);
  unsigned wide=IMM(&x,UINT64_C(0x100000005));
  unsigned narrow=E(&x,AIR_COPY,AIR_U32,wide,0,0,0,0);
  uint64_t result;
  assert(air_cv_const(&x.f,narrow,&result) && result==5);
  unsigned neg=E(&x,AIR_IMM,AIR_I32,0,0,0,0,UINT32_C(0x80000000));
  unsigned cnt=E(&x,AIR_IMM,AIR_I32,0,0,0,0,32);
  unsigned shifted=E(&x,AIR_SAR,AIR_I32,neg,cnt,0,0,0);
  assert(air_cv_const(&x.f,shifted,&result) && result==UINT64_C(0xffffffff80000000));
}

/* Removing a sub-32-bit index conversion from an address drops integer
 * wrap/sign semantics. The contiguous vector lowering cannot model it. */
static void direct_narrow_index(void) {
  for (unsigned bytes=1;bytes<=2;++bytes) for (unsigned mode=0;mode<3;++mode)
    for (unsigned which=0;which<2;++which) {
      Fx x; begin(&x,1); test_x64_features(&x,0); entry_blocks(&x,0);
      unsigned i=GET(&x,0), narrow;
      if (mode==2) {
        narrow=E(&x,AIR_COPY,bytes==1?AIR_U8:AIR_U16,i,0,0,0,0);
        narrow=E(&x,AIR_COPY,AIR_U64,narrow,0,0,0,0);
      } else {
        narrow=E(&x,mode?AIR_SEXT:AIR_ZEXT,AIR_U64,i,0,0,(int)bytes,0);
      }
      unsigned so=OFF(&x,which?i:narrow,4), doff=OFF(&x,which?narrow:i,4);
      unsigned src=ADDR(&x,ARG(&x,1),so), dst=ADDR(&x,ARG(&x,0),doff);
      ST(&x,dst,BIN(&x,AIR_ADD,LD(&x,src,4,0),IMM(&x,1)),4); body_end(&x);
      assert(air_valid(&x.f));
      AirFunction w={0};
      assert(!air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
    }
}

/* A widened packed logical shift must not observe discarded bits of the
 * 64-bit load through a typed 32-bit COPY. */
static void direct_typed_right_shift(void) {
  if (!(air_cpu_features() & AIR_CPU_AVX2)) return;
  for (unsigned in_w=4;in_w<=8;in_w*=2) {
    for (unsigned out_w=2;out_w<=8;out_w*=2) {
      Fx x; begin(&x,1); test_x64_features(&x,AIR_FEATURE_AVX2|AIR_FEATURE_SSE4_1); entry_blocks(&x,0);
      unsigned i=GET(&x,0);
      unsigned src=ADDR(&x,ARG(&x,1),OFF(&x,i,in_w));
      unsigned dst=ADDR(&x,ARG(&x,0),OFF(&x,i,out_w));
      unsigned val=E(&x,AIR_COPY,AIR_U32,LD(&x,src,in_w,0),0,0,0,0);
      unsigned count=E(&x,AIR_IMM,AIR_U32,0,0,0,0,17);
      unsigned shr=E(&x,AIR_SHR,AIR_U32,val,count,0,0,0);
      unsigned widened=E(&x,AIR_ZEXT,AIR_U64,shr,0,0,4,0);
      ST(&x,dst,widened,out_w);body_end(&x);
      assert(air_valid(&x.f));
      AirFunction w={0};
      int accepted=air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2|AIR_CPU_SSE4_1|AIR_CPU_AVX|AIR_CPU_AVX2);
      if(in_w==8) assert(!accepted);
      if(in_w==4 && out_w==4) assert(accepted);
      AirFunction *chosen=accepted?&w:&x.f;
      assert(air_valid(chosen));
      chosen->loop_vectorize=0; chosen->use_cfg_analysis=0;
      AirMachineCode mc={0};assert(air_compile_copy(AIR_TARGET_X64_SYSV,chosen,&mc));
      void *pv=exec_code(&mc);
      uint64_t src64[128]; uint32_t src32[128];
      uint8_t got[1024]={0}, want[1024]={0};
      for(unsigned j=0;j<128;++j) {
        src32[j]=(j*UINT32_C(0x129fe632)+7u);
        src64[j]=UINT64_C(0x0000ffff00000000)|src32[j];
      }
      for(unsigned j=0;j<65;++j) {
        uint64_t v=src32[j]>>17;
        memcpy(want+j*out_w,&v,out_w);
      }
      assert(((Call5)pv)(got,in_w==8?(void*)src64:(void*)src32,NULL,65,0)==65);
      assert(!memcmp(got,want,sizeof got));
      assert(!munmap(pv,mc.size));air_machine_code_dispose(&mc);
      if(accepted)air_vectorize_dispose(&x.f,&w);
    }
  }
}

static void differential(Fx *x, unsigned w, uint64_t n, unsigned dstoff,
                         unsigned srcoff, unsigned otheroff, uint64_t acc,
                         int expect_vec) {
  AirMachineCode vec={0}, scalar={0};
  x->f.loop_vectorize=0; x->f.use_cfg_analysis=0;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&scalar));
  x->f.loop_vectorize=1; x->f.use_cfg_analysis=1;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&vec));
  if (expect_vec) assert(widened(x,&(AirFunction){0}) == 1);
  void *v=exec_code(&vec), *s=exec_code(&scalar);
  uint8_t in[GBUF], want[GBUF], got[GBUF];
  uint64_t seed=12345;
  for (unsigned i=0;i<GBUF;i++) {
    seed=seed*UINT64_C(6364136223846793005)+1;
    in[i]=(uint8_t)(seed>>56);
  }
  memcpy(want,in,GBUF);
  memcpy(got,in,GBUF);
  Call5 cs=(Call5)s, cv=(Call5)v;
  uint64_t rs=cs(want+dstoff,want+srcoff,want+otheroff,n,acc);
  uint64_t rv=cv(got+dstoff,got+srcoff,got+otheroff,n,acc);
  assert(rs==rv && !memcmp(want,got,GBUF));
  assert(!munmap(v,vec.size) && !munmap(s,scalar.size));
  air_machine_code_dispose(&vec); air_machine_code_dispose(&scalar);
  (void)w;
}
#endif

/* Both header orientations implement the same counted fill. Keep the
 * operands as word-sized bit patterns: signedness belongs to the predicate. */
static void ordinary_signed_bounds(void) {
  for (int invert=0;invert<2;invert++) {
    Fx x; begin(&x,1);
    SET(&x,0,IMM(&x,0)); seal(&x,AIR_NEXT,0,0);
    unsigned i=GET(&x,0), n=ARG(&x,3);
    seal(&x,AIR_JNZ,CMP(&x,invert?AIR_CC_SGE:AIR_CC_SLT,i,n),3);
    if (!invert) seal(&x,AIR_RET,GET(&x,0),0);
    i=GET(&x,0);
    unsigned dst=ADDR(&x,ARG(&x,0),i);
    ST(&x,dst,IMM(&x,42),1); body_end(&x);
    if (invert) seal(&x,AIR_RET,GET(&x,0),0);
    assert(air_valid(&x.f));

    AirFunction w={0};
    assert(air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
    assert(air_valid(&w));
    const AirBlock *g=&w.block[1];
    int signed_cap=0;
    for (unsigned j=g->start;j<g->end;j++) {
      const AirValue *v=&w.v[j];
      if (v->op==AIR_ICMP && v->aux==AIR_CC_UGT &&
          w.v[v->a].op==AIR_ARG && w.v[v->a].imm==3 &&
          w.v[v->b].op==AIR_IMM && w.v[v->b].imm==INT64_MAX) signed_cap=1;
    }
    assert(signed_cap && g->exit==AIR_JNZ);
    free(w.v); free(w.block);
#if defined(__linux__) && defined(__x86_64__)
    AirMachineCode code={0};
    assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&code));
    void *entry=exec_code(&code);
    const int lens[]={-1,0,5,128,135};
    for (unsigned j=0;j<sizeof lens/sizeof *lens;j++) {
      unsigned char data[160]={0};
      unsigned expected=lens[j]>0?(unsigned)lens[j]:0;
      assert(((Call5)entry)(data,data,data,(uint64_t)(int64_t)lens[j],0)==expected);
      for (unsigned k=0;k<sizeof data;k++) assert(data[k]==(k<expected?42:0));
    }
    assert(!munmap(entry,code.size));
    air_machine_code_dispose(&code);
    /* Negative signed limits must not enter the vector body: the scalar
       header is false immediately, so any vector read or write is out of
       range. Compare the vector and scalar executions at the boundaries. */
    if (!invert) {
      const int64_t limits[] = {-1,-2,-128,INT64_MIN,0,1,5,15,16,17,128,135};
      for (unsigned j=0;j<sizeof limits/sizeof *limits;j++)
        differential(&x,1,(uint64_t)limits[j],0,0,0,0,1);
    }
#endif
  }
}
/* Two sequential fill loops, for the multi-loop budget. Block order keeps
 * each header's exit as its fallthrough: 0 entry, 1 h1, 2 after1, 3 body1,
 * 4 h2, 5 exit, 6 body2. */
static void build_two_fills(Fx *x) {
  begin(x,1);
  SET(x,0,IMM(x,0));
  seal(x,AIR_JMP,0,1);
  unsigned i=GET(x,0), n=ARG(x,3), c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,3);
  SET(x,0,IMM(x,0));
  seal(x,AIR_JMP,0,4);
  i=GET(x,0); unsigned off=OFF(x,i,4), a=ADDR(x,ARG(x,0),off);
  ST(x,a,ARG(x,2),4);
  SET(x,0,BIN(x,AIR_ADD,i,IMM(x,1)));
  seal(x,AIR_JMP,0,1);
  i=GET(x,0); n=ARG(x,3); c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,6);
  seal(x,AIR_RET,IMM(x,0),0);
  i=GET(x,0); off=OFF(x,i,4); a=ADDR(x,ARG(x,1),off);
  ST(x,a,ARG(x,2),4);
  SET(x,0,BIN(x,AIR_ADD,i,IMM(x,1)));
  seal(x,AIR_JMP,0,4);
  assert(air_valid(&x->f));
}

/* any/all: acc = acc OR/AND (a[i] EQ/NE k), canonical while shape. */
static void build_any_all(Fx *x, unsigned w, int any, int ne) {
  begin(x,1);
  SET(x,0,IMM(x,0));
  SET(x,1,IMM(x,any?0:1));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0), n=ARG(x,3), c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,3);
  seal(x,AIR_RET,GET(x,1),0);
  i=GET(x,0);
  unsigned off=OFF(x,i,w), a=ADDR(x,ARG(x,0),off), v=LD(x,a,w,0);
  unsigned cond=CMP(x,ne?AIR_CC_NE:AIR_CC_EQ,v,ARG(x,1));
  unsigned acc=GET(x,1);
  SET(x,1,BIN(x,any?AIR_OR:AIR_AND,acc,cond));
  SET(x,0,BIN(x,AIR_ADD,i,IMM(x,1)));
  seal(x,AIR_JMP,0,1);
  assert(air_valid(&x->f));
}

/* Early-exit search: return the first i with a[i] EQ/NE k, else n. */
static void build_search(Fx *x, unsigned w, int ne) {
  begin(x,1);
  SET(x,0,IMM(x,0));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0), n=ARG(x,2), c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,3);
  seal(x,AIR_RET,GET(x,0),0);
  i=GET(x,0);
  unsigned off=OFF(x,i,w), a=ADDR(x,ARG(x,0),off), v=LD(x,a,w,0);
  unsigned hit=CMP(x,ne?AIR_CC_NE:AIR_CC_EQ,v,ARG(x,1));
  seal(x,AIR_JNZ,hit,2);
  SET(x,0,BIN(x,AIR_ADD,GET(x,0),IMM(x,1)));
  seal(x,AIR_JMP,0,1);
  assert(air_valid(&x->f));
}

#if defined(__linux__) && defined(__x86_64__)
static void differential_rotated_fill(Fx *x, unsigned width, uint64_t n,
                                      unsigned value, unsigned dstoff) {
  AirMachineCode vec={0}, scalar={0};
  x->f.loop_vectorize=0; x->f.use_cfg_analysis=0;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&scalar));
  x->f.loop_vectorize=1; x->f.use_cfg_analysis=1;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&vec));
  void *v=exec_code(&vec), *s=exec_code(&scalar);
  uint8_t in[GBUF], want[GBUF], got[GBUF];
  uint64_t seed=99;
  for (unsigned i=0;i<GBUF;i++) { seed=seed*UINT64_C(6364136223846793005)+1; in[i]=(uint8_t)(seed>>56); }
  memcpy(want,in,GBUF); memcpy(got,in,GBUF);
  CallMix cs=(CallMix)s, cv=(CallMix)v;
  uint64_t rs=cs(want+dstoff,n,value,0,0), rv=cv(got+dstoff,n,value,0,0);
  assert(rs==rv && !memcmp(want,got,GBUF));
  assert(!munmap(v,vec.size) && !munmap(s,scalar.size));
  air_machine_code_dispose(&vec); air_machine_code_dispose(&scalar);
}
#endif

static void differential_mask(Fx *x, unsigned w, uint64_t n, uint64_t key,
                              unsigned offset, uint64_t plant, int uniform,
                              int expect_vec) {
  AirMachineCode vec={0}, scalar={0};
  x->f.loop_vectorize=0; x->f.use_cfg_analysis=0;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&scalar));
  x->f.loop_vectorize=1; x->f.use_cfg_analysis=1;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&vec));
  if (expect_vec) assert(widened(x,&(AirFunction){0}));
  void *v=exec_code(&vec), *s=exec_code(&scalar);
  uint8_t in[GBUF], want[GBUF], got[GBUF];
  uint64_t seed=7;
  for (unsigned i=0;i<GBUF;i++) { seed=seed*UINT64_C(6364136223846793005)+1; in[i]=(uint8_t)(seed>>56); }
  if (uniform) {
    for (uint64_t j=0;j<n;j++) memcpy(in+offset+j*w,&key,w);
  } else if (plant<n) {
    memcpy(in+offset+plant*w,&key,w);
  }
  memcpy(want,in,GBUF); memcpy(got,in,GBUF);
  CallMix cs=(CallMix)s, cv=(CallMix)v;
  uint64_t rs=cs(want+offset,key,n,0,0), rv=cv(got+offset,key,n,0,0);
  assert(rs==rv && !memcmp(want,got,GBUF));
  assert(!munmap(v,vec.size) && !munmap(s,scalar.size));
  air_machine_code_dispose(&vec); air_machine_code_dispose(&scalar);
  (void)w;
}

static void negative_cases(void) {
  Fx x;
  AirFunction w={0};
  /* Opt-in gate. */
  build_map(&x,4,AIR_XOR,0,0); x.f.loop_vectorize=0;
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Raw assembly is an opaque barrier. */
  build_map(&x,4,AIR_XOR,0,0); x.f.nasms=1;
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Calls are opaque effects. */
  build_map(&x,4,AIR_XOR,0,0); x.f.ncalls=1;
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* The limit may not be the induction slot itself. */
  build_map(&x,4,AIR_XOR,0,0);
  for (unsigned k=x.b[1].start;k<x.b[1].end;k++)
    if (x.v[k].op==AIR_ARG && x.v[k].imm==3) { x.v[k].op=AIR_VGET; x.v[k].imm=0; break; }
  assert(air_valid(&x.f) && !air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Nonzero induction start. */
  build_map(&x,4,AIR_XOR,0,0); x.v[air_vec_find_set(&x.f,0,0)].imm=2;
  assert(air_valid(&x.f) && !air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Second entry into the loop body. */
  build_map(&x,4,AIR_XOR,0,0); x.b[2].exit=AIR_JMP; x.b[2].target=3;
  assert(air_valid(&x.f) && !air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Extra memory write in the body. Turn one load into a store and redirect
     its former users to the address so the IR stays SSA-valid. */
  build_map(&x,4,AIR_XOR,0,0);
  for (unsigned k=x.b[3].start;k<x.b[3].end;k++)
    if (x.v[k].op==AIR_LOAD) {
      unsigned addr=x.v[k].a;
      x.v[k].op=AIR_STORE; x.v[k].b=addr;
      for (unsigned j=k+1;j<x.f.nv;j++) {
        int n=air_mode_arity(x.v[j].op, x.v[j].aux);
        if (n>=1 && x.v[j].a==k) x.v[j].a=addr;
        if (n>=2 && x.v[j].b==k) x.v[j].b=addr;
        if (n==3 && x.v[j].c==k) x.v[j].c=addr;
      }
      for (unsigned j=0;j<x.f.nb;j++)
        if (air_exit_has_value(x.f.block[j].exit) && x.f.block[j].result==k)
          x.f.block[j].result=addr;
      break;
    }
  assert(air_valid(&x.f) && !air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Volatile access. */
  build_map(&x,4,AIR_XOR,0,0);
  for (unsigned k=x.b[3].start;k<x.b[3].end;k++)
    if (x.v[k].op==AIR_LOAD) { x.v[k].aux|=64; break; }
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Base depends on the induction variable. */
  build_map(&x,4,AIR_XOR,0,0);
  for (unsigned k=x.b[3].start;k<x.b[3].end;k++)
    if (x.v[k].op==AIR_ARG && x.v[k].imm==0) { x.v[k].op=AIR_VGET; x.v[k].imm=0; break; }
  assert(air_valid(&x.f) && !air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Non-unit stride. */
  build_map(&x,4,AIR_XOR,0,0);
  for (unsigned k=x.b[3].start;k<x.b[3].end;k++)
    if (x.v[k].op==AIR_SHL) { x.v[x.v[k].b].imm=3; break; }
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Zero-extended 32-bit sums use 64-bit lanes; signed sums are not exact. */
  build_reduce(&x,4,0,1);
  assert(air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  free(w.v); free(w.block); w=(AirFunction){0};
  build_reduce(&x,4,1,1);
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* 32-bit signed min/max are supported; 64-bit lanes are not yet. */
  build_reduce(&x,4,1,2);
  assert(air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  free(w.v); free(w.block); w=(AirFunction){0};
  build_reduce(&x,8,1,2);
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  /* Signed byte min is unsupported; unsigned byte min is supported. */
  build_reduce(&x,1,1,2);
  assert(!air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  build_reduce(&x,1,0,2);
  assert(air_vectorize_counted_loop(&x.f,&w,AIR_TARGET_X64_SYSV));
  free(w.v); free(w.block);
}

/* ---------------------------------------------------------------------------
 * VPlan-lite tests: mixed-width maps, multi-statement/multi-store bodies,
 * conditional stores via if-conversion, cost model VF/UF selection,
 * air_aa_access_disjoint elision, and code-size budget.
 * ------------------------------------------------------------------------- */
static void build_widen_map(Fx *x, unsigned sw, unsigned dw, int is_signed,
                            int with_add) {
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0);
  unsigned daddr = ADDR(x, ARG(x, 0), OFF(x, i, dw));
  unsigned saddr = ADDR(x, ARG(x, 1), OFF(x, i, sw));
  unsigned val = LD(x, saddr, sw, is_signed);
  if (with_add) {
    unsigned oaddr = ADDR(x, ARG(x, 2), OFF(x, i, dw));
    val = BIN(x, AIR_ADD, val, LD(x, oaddr, dw, 0));
  }
  ST(x, daddr, val, dw);
  body_end(x);
  assert(air_valid(&x->f));
}

static void build_narrow_map(Fx *x, unsigned sw, unsigned dw, int mode) {
  /* mode 0: direct narrow copy; mode 1: add then narrow; mode 2: shr 4 then narrow */
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0);
  unsigned daddr = ADDR(x, ARG(x, 0), OFF(x, i, dw));
  unsigned saddr = ADDR(x, ARG(x, 1), OFF(x, i, sw));
  unsigned val = LD(x, saddr, sw, 0);
  if (mode == 1) {
    unsigned oaddr = ADDR(x, ARG(x, 2), OFF(x, i, sw));
    val = BIN(x, AIR_ADD, val, LD(x, oaddr, sw, 0));
  } else if (mode == 2) {
    val = BIN(x, AIR_SHR, val, IMM(x, 4));
  }
  ST(x, daddr, val, dw);
  body_end(x);
  assert(air_valid(&x->f));
}

/* Multi-statement, multi-store body with shared subexpression:
 *   t = src[i] + other[i];
 *   dst1[i] = t ^ 0x55aa55aa;
 *   dst2[i] = t - src[i]; (written to arg0 + 0 and arg4 as second dst!)
 * Uses arg0=dst1, arg1=src, arg2=other, arg3=n, arg4=dst2 (pointer). */
static void build_multi_store(Fx *x, unsigned w) {
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0), off = OFF(x, i, w);
  unsigned d1 = ADDR(x, ARG(x, 0), off);
  unsigned d2 = ADDR(x, ARG(x, 4), off);
  unsigned s1 = ADDR(x, ARG(x, 1), off);
  unsigned s2 = ADDR(x, ARG(x, 2), off);
  unsigned v1 = LD(x, s1, w, 0), v2 = LD(x, s2, w, 0);
  unsigned t = BIN(x, AIR_ADD, v1, v2);
  ST(x, d1, BIN(x, AIR_XOR, t, IMM(x, 0x55aa55aaULL)), w);
  ST(x, d2, BIN(x, AIR_SUB, t, v1), w);
  body_end(x);
  assert(air_valid(&x->f));
}

/* Two stores of different widths in one body.
 *   unsafe: dst8[i] = src8[i] + 1;  dst32[i] = src32[i] + 1;
 * The byte op would touch 16 bytes while a chunk owns only vf = 4 bytes,
 * so the plan must be rejected.
 *   safe:   dst8[i] = (uint8_t)src32a[i]; dst32[i] = src32b[i] + 1;
 * The narrowing store reads/writes exactly vf bytes when src_width equals
 * the plan's max width, so this one must vectorize.
 * unsafe args: arg0=dst8, arg1=src8, arg2=dst32, arg3=n, arg4=src32.
 * safe args:   arg0=dst8, arg1=dst32, arg2=src32a, arg3=n, arg4=src32b. */
static void build_mixed_store_widths(Fx *x, int safe) {
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0), off = OFF(x, i, 4);
  unsigned d8 = ADDR(x, ARG(x, 0), i);
  unsigned d32 = ADDR(x, safe ? ARG(x, 1) : ARG(x, 2), off);
  unsigned s32 = ADDR(x, safe ? ARG(x, 2) : ARG(x, 4), off);
  unsigned v32 = LD(x, s32, 4, 0);
  if (safe) {
    ST(x, d8, v32, 1);
    unsigned s32b = ADDR(x, ARG(x, 4), off);
    ST(x, d32, BIN(x, AIR_ADD, LD(x, s32b, 4, 0), IMM(x, 1)), 4);
  } else {
    unsigned s8 = ADDR(x, ARG(x, 1), i);
    ST(x, d8, BIN(x, AIR_ADD, LD(x, s8, 1, 0), IMM(x, 1)), 1);
    ST(x, d32, BIN(x, AIR_ADD, v32, IMM(x, 1)), 4);
  }
  body_end(x);
  assert(air_valid(&x->f));
}

/* 2-sided diamond if-conversion:
 *   if (a[i] < delta) a[i] = 0; else a[i] -= delta;
 * (LZ4_renormDictT shape: 0 pre, 1 head, 2 exit, 3 body, 4 else, 5 then, 6 latch). */
static void build_if_else_renorm(Fx *x, unsigned w, int is_signed) {
  begin(x, 1);
  SET(x, 0, IMM(x, 0));
  seal(x, AIR_NEXT, 0, 0);
  /* 1: head */
  unsigned i = GET(x, 0), n = ARG(x, 3);
  seal(x, AIR_JNZ, CMP(x, AIR_CC_ULT, i, n), 3);
  /* 2: exit */
  seal(x, AIR_RET, GET(x, 0), 0);
  /* 3: body */
  i = GET(x, 0);
  unsigned a = ADDR(x, ARG(x, 0), OFF(x, i, w));
  unsigned v = LD(x, a, w, is_signed);
  unsigned delta = is_signed ? E(x, AIR_SEXT, AIR_U64, ARG(x, 4), 0, 0, (int)w, 0)
                             : E(x, AIR_ZEXT, AIR_U64, ARG(x, 4), 0, 0, (int)w, 0);
  unsigned cc = CMP(x, is_signed ? AIR_CC_SLT : AIR_CC_ULT, v, delta);
  seal(x, AIR_JNZ, cc, 5); /* taken -> 5 (then), fallthrough -> 4 (else) */
  /* 4: else -> a[i] = a[i] - delta */
  i = GET(x, 0);
  unsigned ea = ADDR(x, ARG(x, 0), OFF(x, i, w));
  ST(x, ea, BIN(x, AIR_SUB, LD(x, ea, w, is_signed), ARG(x, 4)), w);
  seal(x, AIR_JMP, 0, 6);
  /* 5: then -> a[i] = 0 */
  i = GET(x, 0);
  ST(x, ADDR(x, ARG(x, 0), OFF(x, i, w)), IMM(x, 0), w);
  seal(x, AIR_JMP, 0, 6);
  /* 6: latch */
  body_end(x);
  assert(air_valid(&x->f));
}

/* 1-sided diamond conditional store:
 *   if (b[i] > thresh) a[i] = b[i];
 * (0 pre, 1 head, 2 exit, 3 body, 4 then, 5 latch). */
static void build_if_1side(Fx *x, unsigned w, int is_signed, int invert_pol) {
  begin(x, 1);
  SET(x, 0, IMM(x, 0));
  seal(x, AIR_NEXT, 0, 0);
  /* 1: head */
  seal(x, AIR_JNZ, CMP(x, AIR_CC_ULT, GET(x, 0), ARG(x, 3)), 3);
  /* 2: exit */
  seal(x, AIR_RET, GET(x, 0), 0);
  /* 3: body */
  unsigned i = GET(x, 0);
  unsigned bv = LD(x, ADDR(x, ARG(x, 1), OFF(x, i, w)), w, is_signed);
  unsigned thr = is_signed ? E(x, AIR_SEXT, AIR_U64, ARG(x, 4), 0, 0, (int)w, 0)
                           : E(x, AIR_ZEXT, AIR_U64, ARG(x, 4), 0, 0, (int)w, 0);
  AirOp cc = invert_pol ? (is_signed ? AIR_CC_SLE : AIR_CC_ULE)
                        : (is_signed ? AIR_CC_SGT : AIR_CC_UGT);
  /* If invert_pol: taken jumps to latch (5), fallthrough runs then (4). */
  seal(x, AIR_JNZ, CMP(x, cc, bv, thr), invert_pol ? 5 : 4);
  if (!invert_pol) {
    /* Wait: JNZ target=4, fallthrough=4 would be identical; put a jmp in 4 -> 5,
     * so target=5 is merge when invert_pol=1. For invert_pol=0 swap blocks below. */
  }
  /* 4: then */
  i = GET(x, 0);
  unsigned bv2 = LD(x, ADDR(x, ARG(x, 1), OFF(x, i, w)), w, is_signed);
  ST(x, ADDR(x, ARG(x, 0), OFF(x, i, w)), bv2, w);
  seal(x, AIR_JMP, 0, 5);
  /* 5: latch */
  body_end(x);
  assert(air_valid(&x->f));
}

static void build_if_rmw_n(Fx *x, unsigned w, int mul, int twice);

/* 1-sided conditional in-place update whose condition never reads the
 * updated array:  if (c[i] != 0) a[i] = a[i] OP k;
 * The arm load from `a` is safe because the blend materializes (and NULL
 * checks) the same store base unconditionally.  The JNZ goes to the merge
 * (latch) so the store arm is the fallthrough, matching the matcher's
 * 1-sided diamond form.  0 pre, 1 head, 2 exit, 3 body, 4 then, 5 merge. */
static void build_if_rmw(Fx *x, unsigned w, int mul) {
  build_if_rmw_n(x, w, mul, 0);
}
static void build_if_rmw_n(Fx *x, unsigned w, int mul, int twice) {
  begin(x, 1);
  SET(x, 0, IMM(x, 0));
  seal(x, AIR_NEXT, 0, 0);
  seal(x, AIR_JNZ, CMP(x, AIR_CC_ULT, GET(x, 0), ARG(x, 3)), 3);
  seal(x, AIR_RET, GET(x, 0), 0);
  unsigned i = GET(x, 0), off = OFF(x, i, w);
  unsigned cv = LD(x, ADDR(x, ARG(x, 2), off), w, 0);
  seal(x, AIR_JNZ, CMP(x, AIR_CC_EQ, cv, IMM(x, 0)), 5);
  /* 4: then */
  i = GET(x, 0);
  unsigned av = ADDR(x, ARG(x, 0), OFF(x, i, w));
  unsigned nv = LD(x, av, w, 0);
  nv = mul ? BIN(x, AIR_MUL, nv, IMM(x, 3)) : BIN(x, AIR_ADD, nv, IMM(x, 7));
  ST(x, av, nv, w);
  if (twice) {
    /* The second load reads a[i] after the first store; the hoisted vector
     * load cannot reproduce that order, so the plan must be rejected. */
    unsigned av2 = ADDR(x, ARG(x, 0), OFF(x, GET(x, 0), w));
    ST(x, av2, BIN(x, AIR_ADD, LD(x, av2, w, 0), IMM(x, 9)), w);
  }
  seal(x, AIR_JMP, 0, 5);
  /* 5: merge/latch */
  body_end(x);
  assert(air_valid(&x->f));
}

/* Unary map: dst_w[i] = OP src_w[i] for NEG or BNOT. */
static void build_unary_map(Fx *x, AirOp op, unsigned w) {
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0), off = OFF(x, i, w);
  unsigned v = LD(x, ADDR(x, ARG(x, 1), off), w, 0);
  ST(x, ADDR(x, ARG(x, 0), off), E(x, op, AIR_U64, v, 0, 0, 0, 0), w);
  body_end(x);
  assert(air_valid(&x->f));
}

/* Byte map with an op that has no byte lane form:
 *   dst_u8[i] = (uint8_t)((int8_t/uint8_t)src_u8[i] OP k)
 * The plan must promote to 16-bit lanes and truncate back to the byte store. */
static void build_promote_map(Fx *x, AirOp op, int is_signed) {
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0), addr = ADDR(x, ARG(x, 1), i);
  unsigned v = LD(x, addr, 1, is_signed);
  unsigned k = IMM(x, op == AIR_MUL ? 7 : 3);
  ST(x, ADDR(x, ARG(x, 0), i), BIN(x, op, v, k), 1);
  body_end(x);
  assert(air_valid(&x->f));
}

/* Inline AIR_SELECT ternary map: dst[i] = (src[i] == k) ? other[i] : src[i]. */
static void build_select_map(Fx *x, unsigned w) {
  begin(x, 1);
  entry_blocks(x, 0);
  unsigned i = GET(x, 0), off = OFF(x, i, w);
  unsigned sv = LD(x, ADDR(x, ARG(x, 1), off), w, 0);
  unsigned ov = LD(x, ADDR(x, ARG(x, 2), off), w, 0);
  unsigned kv = w < 8 ? E(x, AIR_ZEXT, AIR_U64, ARG(x, 4), 0, 0, (int)w, 0) : ARG(x, 4);
  unsigned res = SEL(x, CMP(x, AIR_CC_EQ, sv, kv), ov, sv);
  ST(x, ADDR(x, ARG(x, 0), off), res, w);
  body_end(x);
  assert(air_valid(&x->f));
}

static void test_vplan_lite(unsigned real) {
  Fx x;
  AirFunction w = {0};

  /* 1. Cost model: n=16 width=4 (chacha_block shape) vectorizes with UF<=2;
   *    n=8 width=4 stays rejected. */
  build_map(&x, 4, AIR_ADD, 0, 0); set_limit_imm(&x, 16);
  assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
  {
    unsigned vops = 0;
    for (unsigned i = 0; i < w.nv; ++i)
      vops += w.v[i].op == AIR_V128_LANE_MEM || w.v[i].op == AIR_V128_LANE_RR;
    assert(vops >= 1 && vops <= 2); /* UF=1 or UF=2, not 4 */
  }
  free(w.v); free(w.block); w = (AirFunction){0};

  /* 2. Multi-loop function with tight code-size budget stops once budget is spent. */
  build_two_fills(&x);
  {
    AirCvPolicy tight = {4, 4096, 4, 80};
    AirFunction wt = {0};
    assert(air_vectorize_counted_loop_policy(&x.f, &wt, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2, &tight));
    unsigned vops = 0;
    for (unsigned i = 0; i < wt.nv; ++i)
      vops += wt.v[i].op == AIR_V128_BIN_MEM || wt.v[i].op == AIR_V128_STORE;
    assert(vops >= 1 && vops <= 5); /* budget allowed only 1 loop (and stepped UF down if needed) */
    free(wt.v); free(wt.block);
  }

  /* 2b. Tier policy: Tier 1 is capped (2 chunks, 48 values, 1 loop) while
   *     Tier 2 is aggressive (4 chunks, 1024 values, 4 loops).  Both must
   *     vectorize, and Tier 2 must widen strictly more of the function. */
  build_two_fills(&x);
  {
    AirCvPolicy t1 = {2, 48, 1, 512};
    AirCvPolicy t2 = {4, 1024, 4, 4096};
    AirFunction f1 = {0}, f2 = {0};
    /* The 48-value Tier-1 cap can decline even a simple fill; Tier 2 accepts. */
    int ok1 = air_vectorize_counted_loop_policy(&x.f, &f1, AIR_TARGET_X64_SYSV,
                                                AIR_CPU_SSE2, &t1);
    assert(air_vectorize_counted_loop_policy(&x.f, &f2, AIR_TARGET_X64_SYSV,
                                             AIR_CPU_SSE2, &t2));
    unsigned n1 = ok1 ? count_vec_ops(&f1) : 0, n2 = count_vec_ops(&f2);
    assert(n2 >= 1 && n2 > n1);
    if (ok1) { free(f1.v); free(f1.block); }
    free(f2.v); free(f2.block);
  }

  /* 3. Multi-ISA widen/narrow/if-conv/multi-store compile cleanly on AArch64 and
   *    Wasm64 with zero x64-only ops; x64-only search/movemask is rejected on
   *    non-x64, and RV64 rejects all vector shapes. */
  {
    const AirTarget tgts[2] = {AIR_TARGET_AARCH64, AIR_TARGET_WASM64};
    for (unsigned ti = 0; ti < 2; ++ti) {
      AirTarget t = tgts[ti];
      AirMachineCode mc = {0};
      build_widen_map(&x, 1, 4, 0, 0);
      assert(air_vectorize_counted_loop(&x.f, &w, t));
      free(w.v); free(w.block); w = (AirFunction){0};
      assert(air_compile_copy(t, &x.f, &mc));
      air_machine_code_dispose(&mc);

      build_narrow_map(&x, 4, 1, 0);
      assert(air_vectorize_counted_loop(&x.f, &w, t));
      free(w.v); free(w.block); w = (AirFunction){0};
      assert(air_compile_copy(t, &x.f, &mc));
      air_machine_code_dispose(&mc);

      build_if_else_renorm(&x, 4, 0);
      assert(air_vectorize_counted_loop(&x.f, &w, t));
      for (unsigned i = 0; i < w.nv; ++i)
        assert(!(w.v[i].op >= AIR_X64_V128_CMP && w.v[i].op <= AIR_X64_V128_MOVNTDQ));
      free(w.v); free(w.block); w = (AirFunction){0};
      assert(air_compile_copy(t, &x.f, &mc));
      air_machine_code_dispose(&mc);

      build_multi_store(&x, 4);
      assert(air_vectorize_counted_loop(&x.f, &w, t));
      free(w.v); free(w.block); w = (AirFunction){0};
      assert(air_compile_copy(t, &x.f, &mc));
      air_machine_code_dispose(&mc);

      build_search(&x, 4, 0);
      assert(!air_vectorize_counted_loop(&x.f, &w, t));
    }
    build_widen_map(&x, 1, 4, 0, 0);
    assert(!air_vectorize_counted_loop(&x.f, &w, AIR_TARGET_RV64));
    build_if_else_renorm(&x, 4, 0);
    assert(!air_vectorize_counted_loop(&x.f, &w, AIR_TARGET_RV64));
  }

  /* 4. Multi-store air_aa_access_disjoint elides write-write & write-read checks. */
  {
    build_multi_store(&x, 4);
    AirFunction w1 = {0}, w2 = {0};
    assert(air_vectorize_counted_loop_features(&x.f, &w1, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    unsigned g1 = w1.block[1].end - w1.block[1].start;
    uint8_t rargs[5] = {1, 1, 1, 0, 1};
    x.f.param_restrict = rargs;
    assert(air_vectorize_counted_loop_features(&x.f, &w2, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    unsigned g2 = w2.block[1].end - w2.block[1].start;
    assert(g2 < g1);
    free(w1.v); free(w1.block); free(w2.v); free(w2.block);
  }

  /* 4a. Byte multiplies/shifts promote to 16-bit lanes and truncate back. */
  {
    const AirOp ops[] = {AIR_MUL, AIR_SHL, AIR_SHR, AIR_SAR};
    for (unsigned oi = 0; oi < sizeof ops / sizeof *ops; ++oi)
      for (int sgn = 0; sgn < 2; ++sgn) {
        /* A logical shift of a sign-extended byte is not provably exact at the
         * promoted width (high bits feed the low result byte). */
        if (ops[oi] == AIR_SHR && sgn) continue;
        build_promote_map(&x, ops[oi], sgn);
        assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV,
                                                   AIR_CPU_SSE2));
        free(w.v); free(w.block); w = (AirFunction){0};
      }
  }

  /* 4d. Conditional in-place update: arm loads from the blend's own store
   * base are allowed (the address is unconditional and NULL-checked). */
  for (unsigned rw = 1; rw <= 2; rw *= 2) {
    /* The 5-recipe 32-bit blend is declined by the SSE2 cost model, and a
     * 32-bit lane multiply needs SSE4.1, so stop at 16 bits here. */
    build_if_rmw(&x, rw, rw == 2);
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    free(w.v); free(w.block); w = (AirFunction){0};
    build_if_rmw_n(&x, rw, rw == 2, 1);
    assert(!air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
  }

  /* 4c. Unary NEG/BNOT maps at every width. */
  for (unsigned uw = 1; uw <= 8; uw *= 2) {
    build_unary_map(&x, AIR_NEG, uw);
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    free(w.v); free(w.block); w = (AirFunction){0};
    build_unary_map(&x, AIR_BNOT, uw);
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    free(w.v); free(w.block); w = (AirFunction){0};
  }

  /* 4b. Mixed-width multi-store coverage: a byte-width op beside a 32-bit
   * op would touch bytes the chunk does not own (rejected); a narrowing
   * store whose source width equals max_width is exact (accepted). */
  {
    build_mixed_store_widths(&x, 0);
    assert(!air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    build_mixed_store_widths(&x, 1);
    assert(air_vectorize_counted_loop_features(&x.f, &w, AIR_TARGET_X64_SYSV, AIR_CPU_SSE2));
    free(w.v); free(w.block); w = (AirFunction){0};
  }

#if defined(__linux__) && defined(__x86_64__)
  /* Run differential native execution for SSE2, and also AVX2 if host supports it. */
  for (int use_avx2 = 0; use_avx2 < 2; ++use_avx2) {
    if (use_avx2 && !(real & AIR_CPU_AVX2)) break;
    uint16_t feat = use_avx2 ? (AIR_FEATURE_AVX2 | AIR_FEATURE_SSE4_1) : 0;

    /* Mixed-width widening maps: all legal (sw < dw) pairs, unsigned & signed.
     * On SSE2 (16B), 2-lane 64-bit widen+add has VF=2 (22 vs 22 qcycles) so
     * the cost model rejects it; on AVX2 (32B, VF=4) it becomes profitable! */
    const unsigned wpairs[][2] = {{1,2},{1,4},{2,4},{2,8},{4,8}};
    for (unsigned p = 0; p < sizeof wpairs / sizeof *wpairs; ++p) {
      unsigned sw = wpairs[p][0], dw = wpairs[p][1];
      for (int sgn = 0; sgn < 2; ++sgn) {
        for (int add = 0; add < 2; ++add) {
          build_widen_map(&x, sw, dw, sgn, add);
          test_x64_features(&x,feat);
          int exp_vec = use_avx2 || dw < 8 || !add;
          for (uint64_t n = 0; n <= 40; n += 5)
            differential(&x, dw, n, 0, 512, 1024, 0, exp_vec);
          /* Unaligned and overlapping spans must match scalar. */
          differential(&x, dw, 37, 1, 513, 1025, 0, exp_vec);
          differential(&x, dw, 33, 4, 4, 1024, 0, exp_vec); /* overlap fallback */
          differential(&x, dw, 33, 4, 8, 1024, 0, exp_vec); /* partial overlap */
        }
      }
    }

    /* Mixed-width narrowing maps: all legal (sw > dw) pairs + arithmetic/shift.
     * On SSE2 (16B), 2-lane 64-bit narrow (14 vs 16 qcycles) is declined by
     * the cost model; on AVX2 (32B, VF=4) it vectorizes profitably. */
    const unsigned npairs[][2] = {{2,1},{4,1},{4,2},{8,2},{8,4}};
    for (unsigned p = 0; p < sizeof npairs / sizeof *npairs; ++p) {
      unsigned sw = npairs[p][0], dw = npairs[p][1];
      for (int mode = 0; mode < 3; ++mode) {
        build_narrow_map(&x, sw, dw, mode);
        test_x64_features(&x,feat);
        int exp_vec = use_avx2 || sw < 8;
        for (uint64_t n = 0; n <= 40; n += 5)
          differential(&x, sw, n, 0, 512, 1024, 0, exp_vec);
        differential(&x, sw, 37, 1, 513, 1025, 0, exp_vec);
        differential(&x, sw, 33, 4, 4, 1024, 0, exp_vec); /* overlap fallback */
      }
    }

    /* Multi-statement, multi-store body with shared subexpression. */
    for (unsigned bw = 1; bw <= 4; bw *= 2) {
      build_multi_store(&x, bw);
      test_x64_features(&x,feat);
      AirMachineCode vec = {0}, scalar = {0};
      x.f.loop_vectorize = 0; x.f.use_cfg_analysis = 0;
      assert(air_compile_copy(AIR_TARGET_X64_SYSV, &x.f, &scalar));
      x.f.loop_vectorize = 1; x.f.use_cfg_analysis = 1;
      assert(air_compile_copy(AIR_TARGET_X64_SYSV, &x.f, &vec));
      assert(widened(&x, &(AirFunction){0}));
      void *pv = exec_code(&vec), *ps = exec_code(&scalar);
      uint8_t in[GBUF], want[GBUF], got[GBUF];
      uint64_t seed = 4242;
      for (unsigned i = 0; i < GBUF; ++i) { seed = seed * 6364136223846793005ULL + 1; in[i] = (uint8_t)(seed >> 56); }
      const uint64_t ns[] = {0, 1, 7, 16, 31, 32, 37, 65};
      for (unsigned ni = 0; ni < sizeof ns / sizeof *ns; ++ni) {
        /* Disjoint, unaligned, and write-write overlapping cases. */
        const unsigned offs[][4] = {
          {0, 1024, 2048, 3072},
          {1, 1025, 2049, 3073},
          {0, 1024, 2048, 4},     /* dst1 overlaps dst2 -> fallback */
          {0, 4, 2048, 3072},     /* dst1 overlaps src1 -> fallback */
        };
        for (unsigned oi = 0; oi < 4; ++oi) {
          memcpy(want, in, GBUF); memcpy(got, in, GBUF);
          uint64_t rs = ((Call5)ps)(want + offs[oi][0], want + offs[oi][1],
                                    want + offs[oi][2], ns[ni], (uint64_t)(uintptr_t)(want + offs[oi][3]));
          uint64_t rv = ((Call5)pv)(got + offs[oi][0], got + offs[oi][1],
                                    got + offs[oi][2], ns[ni], (uint64_t)(uintptr_t)(got + offs[oi][3]));
          assert(rs == rv && !memcmp(want, got, GBUF));
        }
      }
      assert(!munmap(pv, vec.size) && !munmap(ps, scalar.size));
      air_machine_code_dispose(&vec); air_machine_code_dispose(&scalar);
    }

    /* Mixed-width multi-store: byte store of a narrowed 32-bit value plus a
     * full 32-bit store. arg0=dst8, arg1=dst32, arg2=src32a, arg3=n, arg4=src32b. */
    {
      build_mixed_store_widths(&x, 1);
      test_x64_features(&x,feat);
      AirMachineCode vec = {0}, scalar = {0};
      x.f.loop_vectorize = 0; x.f.use_cfg_analysis = 0;
      assert(air_compile_copy(AIR_TARGET_X64_SYSV, &x.f, &scalar));
      x.f.loop_vectorize = 1; x.f.use_cfg_analysis = 1;
      assert(air_compile_copy(AIR_TARGET_X64_SYSV, &x.f, &vec));
      assert(widened(&x, &(AirFunction){0}));
      void *pv = exec_code(&vec), *ps = exec_code(&scalar);
      uint8_t in[GBUF], want[GBUF], got[GBUF];
      uint64_t seed = 777;
      for (unsigned i = 0; i < GBUF; ++i) { seed = seed * 6364136223846793005ULL + 1; in[i] = (uint8_t)(seed >> 56); }
      const uint64_t ns[] = {0, 1, 5, 7, 16, 31, 37, 65};
      for (unsigned ni = 0; ni < sizeof ns / sizeof *ns; ++ni) {
        const unsigned offs[][4] = {{0, 1024, 2048, 3072}, {1, 1025, 2049, 3073}};
        for (unsigned oi = 0; oi < 2; ++oi) {
          memcpy(want, in, GBUF); memcpy(got, in, GBUF);
          uint64_t rs = ((Call5)ps)(want + offs[oi][0], want + offs[oi][1],
                                    want + offs[oi][2], ns[ni], (uint64_t)(uintptr_t)(want + offs[oi][3]));
          uint64_t rv = ((Call5)pv)(got + offs[oi][0], got + offs[oi][1],
                                    got + offs[oi][2], ns[ni], (uint64_t)(uintptr_t)(got + offs[oi][3]));
          assert(rs == rv && !memcmp(want, got, GBUF));
        }
      }
      assert(!munmap(pv, vec.size) && !munmap(ps, scalar.size));
      air_machine_code_dispose(&vec); air_machine_code_dispose(&scalar);
    }

    /* Conditional in-place update (arm RMW). */
    for (unsigned rw = 1; rw <= 2; rw *= 2) {
      build_if_rmw(&x, rw, rw == 2);
      test_x64_features(&x,feat);
      for (uint64_t n = 0; n <= 40; n += 5)
        differential(&x, rw, n, 0, 512, 1024, 0, 1);
      differential(&x, rw, 37, 1, 513, 1025, 0, 1);
    }

    /* Unary NEG/BNOT maps. */
    for (unsigned uw = 1; uw <= 8; uw *= 2) {
      const AirOp uops[] = {AIR_NEG, AIR_BNOT};
      for (unsigned oi = 0; oi < 2; ++oi) {
        build_unary_map(&x, uops[oi], uw);
        test_x64_features(&x,feat);
        for (uint64_t n = 0; n <= 40; n += 5)
          differential(&x, uw, n, 0, 512, 1024, 0, 1);
        differential(&x, uw, 37, 1, 513, 1025, 0, 1);
      }
    }

    /* Promoted byte maps: multiply and shifts computed in 16-bit lanes. */
    {
      const AirOp ops[] = {AIR_MUL, AIR_SHL, AIR_SHR, AIR_SAR};
      for (unsigned oi = 0; oi < sizeof ops / sizeof *ops; ++oi)
        for (int sgn = 0; sgn < 2; ++sgn) {
          if (ops[oi] == AIR_SHR && sgn) continue;
          build_promote_map(&x, ops[oi], sgn);
          test_x64_features(&x,feat);
          for (uint64_t n = 0; n <= 40; n += 5)
            differential(&x, 1, n, 0, 512, 1024, 0, 1);
          differential(&x, 1, 37, 1, 513, 1025, 0, 1);
        }
    }

    /* 2-sided if-conversion (LZ4_renormDictT shape, unsigned & signed). */
    for (unsigned bw = 1; bw <= 4; bw *= 2) {
      for (int sgn = 0; sgn < 2; ++sgn) {
        build_if_else_renorm(&x, bw, sgn);
        test_x64_features(&x,feat);
        for (uint64_t n = 0; n <= 40; n += 5)
          differential(&x, bw, n, 0, 0, 0, 0x80, 1);
        differential(&x, bw, 37, 1, 1, 1, 0x40, 1);
      }
    }

    /* 1-sided if-conversion: if (b[i] > thresh) a[i] = b[i].
     * On SSE2 (16B, VF=4), 5-recipe unsigned 32-bit RMW blend is declined by
     * the cost model (54 vs 56 qcycles); signed 32-bit, narrow widths, and
     * AVX2 (VF=8) all vectorize profitably. */
    for (unsigned bw = 1; bw <= 4; bw *= 2) {
      for (int sgn = 0; sgn < 2; ++sgn) {
        build_if_1side(&x, bw, sgn, 1);
        test_x64_features(&x,feat);
        int exp_vec = use_avx2 || bw < 4 || sgn;
        for (uint64_t n = 0; n <= 40; n += 5)
          differential(&x, bw, n, 0, 512, 1024, 0x70, exp_vec);
        differential(&x, bw, 37, 1, 513, 1025, 0x70, exp_vec);
        differential(&x, bw, 33, 0, 4, 1024, 0x70, exp_vec); /* overlap fallback */
      }
    }

    /* Inline AIR_SELECT ternary map (including width 8 EQ64 on AVX2!). */
    for (unsigned bw = 1; bw <= 8; bw *= 2) {
      build_select_map(&x, bw);
      test_x64_features(&x,feat);
      int exp_vec = use_avx2 ? (bw <= 4) : (bw <= 2);
      for (uint64_t n = 0; n <= 40; n += 5)
        differential(&x, bw, n, 0, 512, 1024, 0x41, exp_vec);
      differential(&x, bw, 37, 1, 513, 1025, 0x41, exp_vec);
    }
  }
#endif
  (void)real;
}

/* old = a[i]; a[i] = 7; b[i] = old; -- b must keep the pre-store value. */
static void build_reload_after_store(Fx *x, unsigned w) {
  begin(x,1);
  entry_blocks(x,0);
  unsigned i=GET(x,0), off=OFF(x,i,w);
  unsigned a=ADDR(x,ARG(x,0),off), b=ADDR(x,ARG(x,1),off);
  unsigned old=LD(x,a,w,0);
  ST(x,a,IMM(x,7),w);
  ST(x,b,old,w);
  body_end(x);
  assert(air_valid(&x->f));
}

/* acc ^= x[i] for i = start(ARG4) .. n: exercises the has_start loop bound. */
static void build_reduce_start(Fx *x, unsigned w) {
  begin(x,1);
  SET(x,0,ARG(x,4));
  SET(x,1,IMM(x,0));
  seal(x,AIR_NEXT,0,0);
  unsigned i=GET(x,0), n=ARG(x,3), c=CMP(x,AIR_CC_ULT,i,n);
  seal(x,AIR_JNZ,c,3);
  seal(x,AIR_RET,GET(x,1),0);
  i=GET(x,0);
  unsigned off=OFF(x,i,w), a=ADDR(x,ARG(x,0),off);
  SET(x,1,BIN(x,AIR_XOR,GET(x,1),LD(x,a,w,0)));
  SET(x,0,BIN(x,AIR_ADD,i,IMM(x,1)));
  seal(x,AIR_JMP,0,1);
  assert(air_valid(&x->f));
}

#if defined(__linux__) && defined(__x86_64__)
/* The has_start chunk must not read past n: place n elements right before a
 * PROT_NONE page and run the vectorized loop in a child. */
static void guard_page_reduce_start(Fx *x) {
  AirMachineCode vec={0};
  x->f.loop_vectorize=1; x->f.use_cfg_analysis=1;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x->f,&vec));
  void *pv=exec_code(&vec);
  size_t pg=(size_t)sysconf(_SC_PAGESIZE);
  uint8_t *m=(uint8_t*)mmap(NULL,2*pg,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(m!=MAP_FAILED);
  assert(!mprotect(m+pg,pg,PROT_NONE));
  uint64_t n=33, start=0, w=2;
  uint8_t *base=m+pg-(size_t)n*w;
  for (size_t i=0;i<(size_t)n*w;i++) base[i]=(uint8_t)(i*7+3);
  pid_t pid=fork();
  assert(pid>=0);
  if (pid==0) {
    ((Call5)pv)(base,base,base,n,start);
    _exit(0);
  }
  int st=0;
  assert(waitpid(pid,&st,0)==pid);
  assert(!(WIFSIGNALED(st)&&WTERMSIG(st)==SIGSEGV));
  assert(!munmap(pv,vec.size));
  air_machine_code_dispose(&vec);
  munmap(m,2*pg);
}
#endif

/* Force private frame-load broadcasts through both AVX2 and AVX-512 plans.
 * Keep the load in the input IR rather than relying on front-end promotion. */
static void test_invariant_frame_fill(unsigned real) {
  const unsigned width=8;
  for (unsigned zmm=0; zmm<=1; ++zmm) {
    Fx x;
    begin(&x,1);
    x.f.frame_size=8;
    x.f.cir_frame_private=1;
    test_x64_features(&x,AIR_FEATURE_AVX2|AIR_FEATURE_SSE4_1|
                          (zmm ? AIR_FEATURE_AVX512F : 0));
    ST(&x,E(&x,AIR_FRAME_ADDR,AIR_U64,0,0,0,0,(uint64_t)-8),ARG(&x,4),width);
    entry_blocks(&x,0);
    unsigned i=GET(&x,0), addr=ADDR(&x,ARG(&x,0),OFF(&x,i,width));
    unsigned val=LD(&x,E(&x,AIR_FRAME_ADDR,AIR_U64,0,0,0,0,(uint64_t)-8),width,0);
    ST(&x,addr,val,width);
    body_end(&x);
    assert(air_valid(&x.f));
    AirFunction w={0};
    unsigned features=AIR_CPU_SSE2|AIR_CPU_SSE4_1|AIR_CPU_AVX|AIR_CPU_AVX2|
                      (zmm ? AIR_CPU_AVX512F : 0);
    assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,features));
    unsigned copies=0, full_bcast=0;
    for (unsigned k=0;k<w.nv;++k) {
      const AirValue *v=&w.v[k];
      unsigned want_vb = zmm ? 64u : 32u;
      copies += v->op==AIR_V128_LOAD && air_val_vec_bytes(v)==want_vb;
      full_bcast += v->op==AIR_V128_SPLAT_RR && air_val_vec_bytes(v)==want_vb;
    }
    assert(copies);
    w.loop_vectorize=0;
    AirMachineCode code={0};
    assert(air_compile_copy(AIR_TARGET_X64_SYSV,&w,&code));
#if defined(__linux__) && defined(__x86_64__)
    AirMachineCode resident={0};
    AirCrossRequest request={.allocate=1};
    assert(air_compile_cross_simd(&x.f,&resident,NULL,NULL,&request));
    assert(request.allocated && request.residents && !request.stack);
    for (unsigned mode=0;mode<2;++mode) {
      AirMachineCode *mc=mode ? &resident : &code;
      if ((real&AIR_CPU_AVX2) && (!zmm || (real&AIR_CPU_AVX512F))) {
        void *entry=exec_code(mc);
        Call5 call=(Call5)entry;
        const uint64_t sizes[]={0,1,7,16,63,64,65,257};
        const uint64_t value=UINT64_C(0x8877665544332211);
        for (unsigned s=0;s<sizeof sizes/sizeof *sizes;++s) {
          uint8_t got[257*8+32], want[sizeof got];
          memset(got,0xA5,sizeof got);
          memcpy(want,got,sizeof got);
          for (unsigned j=0;j<sizes[s];++j)
            memcpy(want+8+j*width,&value,width);
          uint64_t ret=call(got+8,NULL,NULL,sizes[s],value);
          if (ret!=sizes[s] || memcmp(got,want,sizeof got)) {
            unsigned wrong=0;
            for (unsigned j=0;j<sizes[s];++j)
              wrong+=memcmp(got+8+j*width,want+8+j*width,width)!=0;
            fprintf(stderr,"invariant fill: ZMM=%u n=%llu wrong=%u\n",zmm,(unsigned long long)sizes[s],wrong);
            assert(0);
          }
        }
        assert(!munmap(entry,mc->size));
      }
    }
    air_machine_code_dispose(&resident);
#else
    (void)real;
#endif
    assert(full_bcast);
    air_machine_code_dispose(&code);
    air_vectorize_dispose(&x.f,&w);
  }
}

int main(void) {
  Fx x;
  ordinary_signed_bounds();
  unsigned real = air_cpu_features();
  test_invariant_frame_fill(real);
  build_two_fills(&x);
  {
    AirCvPolicy one = {4,4096,1,4096}, many = {4,4096,4,8192};
    AirFunction w1={0}, w2={0};
    assert(air_vectorize_counted_loop_policy(&x.f,&w1,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2,&one));
    assert(air_vectorize_counted_loop_policy(&x.f,&w2,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2,&many));
    unsigned c1=0,c2=0;
    for(unsigned i=0;i<w1.nv;i++) c1 += w1.v[i].op==AIR_V128_BIN_MEM || w1.v[i].op==AIR_V128_LOAD;
    for(unsigned i=0;i<w2.nv;i++) c2 += w2.v[i].op==AIR_V128_BIN_MEM || w2.v[i].op==AIR_V128_LOAD;
    assert(c1 == 4 && c2 == 8); /* one unrolled fill per loop */
    free(w1.v); free(w1.block); free(w2.v); free(w2.block);
  }
  /* The main suite always exercises the SSE2 fallback. */
  air_cpu_features_override(AIR_CPU_SSE2);
#if defined(__linux__) && defined(__x86_64__)
  direct_sse2_mul32();
  direct_same_restrict_root();
  direct_typed_constant_bound();
  direct_narrow_index();
  direct_typed_right_shift();
#endif
  negative_cases();
  build_any_all(&x,4,1,0); assert(widened(&x,&(AirFunction){0}));
  build_any_all(&x,4,0,0); assert(widened(&x,&(AirFunction){0}));
  build_any_all(&x,4,1,1); assert(widened(&x,&(AirFunction){0}));
  build_search(&x,4,0); assert(widened(&x,&(AirFunction){0}));
  build_search(&x,4,1); assert(widened(&x,&(AirFunction){0}));
  build_any_all(&x,8,1,0); assert(!widened(&x,&(AirFunction){0})); /* no eq64 */
  build_rotated_fill(&x,4);
  assert(widened(&x,&(AirFunction){0}));
  {
    AirMachineCode code={0};
    assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&code));
    air_machine_code_dispose(&code);
  }
#if defined(__linux__) && defined(__x86_64__)
  {
    /* Regression: a load used after a store to the same address must keep
     * the value it had at the load. a[i] = 7; b[i] = old_a[i] -> b[i] = old. */
    Fx xr;
    for (unsigned w=1;w<=4;w*=2) {
      build_reload_after_store(&xr,w);
      for (uint64_t n=0;n<=40;n+=4) differential(&xr,w,n,0,1024,2048,0,0);
    }
    /* Regression: a runtime IV start must not make the vector loop overrun
     * the trip count (it used to read up to step-1 elements past n). */
    for (unsigned w=1;w<=4;w*=2) {
      build_reduce_start(&xr,w);
      if (w==2) assert(widened(&xr,&(AirFunction){0}));
      for (uint64_t start=0;start<5;start++)
        for (uint64_t n=start;n<start+40;n+=3)
          differential(&xr,w,n,0,64,128,start,0);
    }
    build_reduce_start(&xr,2);
    guard_page_reduce_start(&xr);
  }
  {
    Fx xs; begin(&xs,1);
    build_signed_wrapped_fill(&xs,1,0);
    const int64_t limits[]={INT64_MIN,INT64_MIN+4096,-1,-2,-128,0,1,15,16,17,64,135};
    for (unsigned j=0;j<sizeof limits/sizeof *limits;j++)
      differential(&xs,1,(uint64_t)limits[j],0,0,0,0,1);
  }
  {
    Fx xs; begin(&xs,1);
    build_signed_wrapped_map(&xs,1);
    const int64_t limits[]={INT64_MIN,INT64_MIN+4096,-1,-2,-128,0,1,15,16,17,64,135};
    for (unsigned j=0;j<sizeof limits/sizeof *limits;j++)
      differential(&xs,1,(uint64_t)limits[j],0,0,0,0,1);
  }
  for (unsigned w=1;w<=4;w*=2) {
    for (int any=0;any<2;any++)
      for (int ne=0;ne<2;ne++) {
        build_any_all(&x,w,any,ne);
        for (uint64_t n=0;n<=40;n++) {
          differential_mask(&x,w,n,0x41,0,UINT64_MAX,1,1);
          differential_mask(&x,w,n,0x41,0,n/2,0,1);
        }
      }
    build_search(&x,w,0);
    for (uint64_t n=0;n<=40;n++) {
      differential_mask(&x,w,n,0x41,0,UINT64_MAX,0,1);
      differential_mask(&x,w,n,0x41,0,n?n-1:0,0,1);
      differential_mask(&x,w,n,0x41,0,n/2,0,1);
    }
    build_search(&x,w,1);
    for (uint64_t n=0;n<=40;n++) differential_mask(&x,w,n,0x41,0,n/3,0,1);
  }
  for (unsigned w=4;w<=8;w*=2) {
    build_rotated_fill(&x,w);
    for (uint64_t n=0;n<=40;n++) differential_rotated_fill(&x,w,n,0x5a,0);
    build_rotated_fill(&x,w);
    differential_rotated_fill(&x,w,64,0x1234,w); /* unaligned */
  }
#endif
  for (unsigned w=1;w<=8;w*=2) {
    build_fill(&x,w,0,0x5a);
    assert(widened(&x,&(AirFunction){0}));
    build_fill(&x,w,1,0);
    assert(widened(&x,&(AirFunction){0}));
  }
  const AirOp ops[]={AIR_AND,AIR_OR,AIR_XOR,AIR_ADD,AIR_SUB};
  /* Restrict roots let the shared alias query drop the overlap guard. */
  {
    build_map(&x,4,AIR_XOR,0,0);
    AirFunction w1={0};
    assert(air_vectorize_counted_loop(&x.f,&w1,AIR_TARGET_X64_SYSV));
    unsigned len1=w1.block[1].end-w1.block[1].start;
    free(w1.v); free(w1.block);
    static uint8_t restrict_args[5]={1,1,1,0,0};
    x.f.param_restrict=restrict_args;
    AirFunction w2={0};
    assert(air_vectorize_counted_loop(&x.f,&w2,AIR_TARGET_X64_SYSV));
    unsigned len2=w2.block[1].end-w2.block[1].start;
    free(w2.v); free(w2.block);
    assert(len2 < len1);
  }
  for (unsigned w=1;w<=8;w*=2)
    for (unsigned o=0;o<sizeof ops/sizeof *ops;o++) {
      build_map(&x,w,ops[o],0,0);
      assert(widened(&x,&(AirFunction){0}));
      build_map(&x,w,ops[o],1,0);
      assert(widened(&x,&(AirFunction){0}));
      build_map(&x,w,ops[o],0,1);
      assert(widened(&x,&(AirFunction){0}));
    }
  for (unsigned w=1;w<=8;w*=2) {
    build_reduce(&x,w,0,0);
    assert(widened(&x,&(AirFunction){0}));
    build_reduce(&x,w,0,2);
    assert(widened(&x,&(AirFunction){0}) == (w==1));
    build_reduce(&x,w,1,2);
    assert(widened(&x,&(AirFunction){0}) == (w==2||w==4));
  }
  build_reduce(&x,8,0,1);
  assert(widened(&x,&(AirFunction){0}));
  build_madd(&x,1,0x7fff); assert(widened(&x,&(AirFunction){0}));
  build_madd(&x,1,0x3fff); assert(widened(&x,&(AirFunction){0}));
  build_madd(&x,0,0);      assert(!widened(&x,&(AirFunction){0}));
  build_madd(&x,1,0xffff); assert(!widened(&x,&(AirFunction){0}));
#if defined(__linux__) && defined(__x86_64__)
  for (unsigned w=1;w<=8;w*=2) {
    build_fill(&x,w,0,0x5a);
    for (uint64_t n=0;n<=40;n++)
      differential(&x,w,n,0,64,128,0,n>=32/w);
    build_fill(&x,w,1,0);
    for (uint64_t n=0;n<=40;n+=5)
      differential(&x,w,n,0,64,128,0,n>=32/w);
    build_fill(&x,w,0,0x5a);
    for (unsigned al=1;al<4;al++)
      differential(&x,w,33,al,64+al,128+al,0,1); /* unaligned spans */
  }
  for (unsigned w=1;w<=8;w*=2) {
    const AirOp ops[]={AIR_XOR,AIR_AND,AIR_OR};
    for (unsigned o=0;o<3;o++) {
      build_map(&x,w,ops[o],0,0);
      for (uint64_t n=0;n<=40;n++)
        differential(&x,w,n,0,256,512,0,n>=32/w);
      /* Partial overlap must fall back and still match the scalar loop. */
      differential(&x,w,64,w,w+1,512,0,1);
      differential(&x,w,64,w+1,w,512,0,1);
      differential(&x,w,64,w,w,512,0,1);
      differential(&x,w,64,w,w+8*w,512,0,1);
      for (unsigned al=1;al<4;al++)
        differential(&x,w,33,al,64+al,128+al,0,1); /* unaligned spans */
    }
  }
  build_map(&x,8,AIR_ADD,0,0);
  for (uint64_t n=0;n<=40;n++) differential(&x,8,n,0,256,512,0,n>=4);
  build_map(&x,2,AIR_MUL,0,0);
  for (uint64_t n=0;n<=40;n+=3) differential(&x,2,n,0,256,512,0,n>=16);
  build_map(&x,2,AIR_MUL,0,0);
  assert(widened(&x,&(AirFunction){0}));
  build_map(&x,4,AIR_MUL,0,0);
  { uint32_t saved=x.f.target_features; x.f.target_features=0;
    assert(!widened(&x,&(AirFunction){0})); /* no SSE2 32-bit lane multiply */
    x.f.target_features=saved; }
  for (unsigned w=2;w<=8;w*=2) {
    const AirOp shifts[]={AIR_SHL,AIR_SHR,AIR_SAR};
    for (unsigned o=0;o<3;o++) {
      if (shifts[o]==AIR_SAR) build_map_signed(&x,w,shifts[o]);
      else build_map(&x,w,shifts[o],0,1);
      if (w==8&&shifts[o]==AIR_SAR) assert(!widened(&x,&(AirFunction){0}));
      else for (uint64_t n=0;n<=40;n+=5) differential(&x,w,n,0,256,512,0,n>=32/w);
    }
  }
  for (unsigned w=1;w<=8;w*=2) {
    build_reduce(&x,w,0,0);
    for (uint64_t n=0;n<=40;n+=3) differential(&x,w,n,0,64,128,0,n>=32/w);
    build_reduce(&x,w,0,0);
    for (unsigned al=0;al<4;al++) differential(&x,w,33,al,64+al,128,0,1);
  }
  build_reduce(&x,1,0,2);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,1,n,0,64,128,0,n>=32);
  build_reduce(&x,2,1,2);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,2,n,0,64,128,0,n>=16);
  build_reduce(&x,4,1,2);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,4,n,0,64,128,0,n>=8);
  build_reduce(&x,4,1,3);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,4,n,0,64,128,0,n>=8);
  /* The 32-bit min/max lowering needs aligned operands; unaligned spans must
   * take the scalar guard and still produce the scalar answer. */
  build_reduce(&x,4,1,2);
  differential(&x,4,33,1,65,129,0,1);
  build_reduce(&x,8,0,1);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,8,n,0,64,128,0,n>=4);
  build_reduce(&x,4,0,1);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,4,n,0,64,128,0,n>=8);
  build_madd(&x,1,0x7fff);
  for (uint64_t n=0;n<=64;n+=5) differential(&x,2,n,0,256,512,0,n>=32);
  build_madd(&x,1,0x3fff);
  for (uint64_t n=0;n<=64;n+=5) differential(&x,2,n,0,256,512,0,n>=32);
  build_map(&x,4,AIR_XOR,1,0);
  differential(&x,4,64,0,0,128,0,1);
  build_map(&x,4,AIR_AND,0,1);
  for (uint64_t n=0;n<=64;n+=5) differential(&x,4,n,0,256,512,0,n>=32);
  build_reduce(&x,1,0,3);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,1,n,0,64,128,0,n>=32);
  build_reduce(&x,2,1,3);
  for (uint64_t n=0;n<=64;n+=7) differential(&x,2,n,0,64,128,0,n>=16);
  build_reduce(&x,1,1,0); /* signed byte xor is not exact */
  assert(!widened(&x,&(AirFunction){0}));
#endif
  /* Multi-ISA VPlan-lite: AArch64 NEON and Wasm64 SIMD128 lower the full
   * AIR_V128_LANE_MEM surface (bitwise, arithmetic, 16/32-bit multiply,
   * shifts, reductions, and target-independent compares) with zero x64 ops. */
  {
    const AirTarget multi_targets[2] = {AIR_TARGET_AARCH64, AIR_TARGET_WASM64};
    air_cpu_features_override(0); /* Never depend on host x86 feature probing. */
    for (unsigned ti = 0; ti < 2; ++ti) {
      AirTarget tgt = multi_targets[ti];
      AirMachineCode code = {0};
      AirFunction ww = {0};
      build_fill(&x, 4, 0, 0x5a);
      assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
      for (unsigned i = 0; i < ww.nv; ++i)
        assert(!(ww.v[i].op >= AIR_X64_V128_CMP && ww.v[i].op <= AIR_X64_V128_MOVNTDQ));
      free(ww.v); free(ww.block); ww = (AirFunction){0};
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);

      const AirOp mops[] = {AIR_XOR, AIR_ADD, AIR_SUB, AIR_MUL, AIR_SHL, AIR_SHR, AIR_SAR};
      for (unsigned oi = 0; oi < sizeof(mops)/sizeof(mops[0]); ++oi) {
        if (mops[oi] == AIR_SAR) build_map_signed(&x, 4, AIR_SAR);
        else build_map(&x, 4, mops[oi], 0, mops[oi] == AIR_SHL || mops[oi] == AIR_SHR);
        assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
        for (unsigned i = 0; i < ww.nv; ++i)
          assert(!(ww.v[i].op >= AIR_X64_V128_CMP && ww.v[i].op <= AIR_X64_V128_MOVNTDQ));
        free(ww.v); free(ww.block); ww = (AirFunction){0};
        assert(air_compile_copy(tgt, &x.f, &code));
        air_machine_code_dispose(&code);
      }

      build_map(&x, 8, AIR_ADD, 0, 0);
      assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
      free(ww.v); free(ww.block); ww = (AirFunction){0};
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);

      /* Reductions: XOR, ADD, MIN_S, MAX_S, MIN_U, ADDW32, MADDW. */
      build_reduce(&x, 8, 0, 0);
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);
      build_reduce(&x, 4, 0, 1);
      assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
      free(ww.v); free(ww.block); ww = (AirFunction){0};
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);
      build_reduce(&x, 4, 1, 2);
      assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
      free(ww.v); free(ww.block); ww = (AirFunction){0};
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);
      build_reduce(&x, 1, 0, 3);
      assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
      free(ww.v); free(ww.block); ww = (AirFunction){0};
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);
      build_madd(&x, 1, 0x7fff);
      assert(air_vectorize_counted_loop(&x.f, &ww, tgt));
      free(ww.v); free(ww.block); ww = (AirFunction){0};
      assert(air_compile_copy(tgt, &x.f, &code));
      air_machine_code_dispose(&code);
    }
    /* RV64 stays scalar until RVV lowering is added. */
    build_map(&x, 4, AIR_ADD, 0, 0);
    assert(!air_vectorize_counted_loop(&x.f, &(AirFunction){0}, AIR_TARGET_RV64));
  }
  /* Constant trip counts go through the static cost model. */
  build_map(&x,4,AIR_XOR,0,0); set_limit_imm(&x,8);
  assert(!air_vectorize_counted_loop(&x.f,&(AirFunction){0},AIR_TARGET_X64_SYSV));
  build_map(&x,4,AIR_XOR,0,0); set_limit_imm(&x,1024);
  assert(air_vectorize_counted_loop(&x.f,&(AirFunction){0},AIR_TARGET_X64_SYSV));
  /* Simulated SSE4.1: 32-bit lane multiply is admitted only with the feature. */
  air_cpu_features_override(AIR_CPU_SSE2|AIR_CPU_SSE4_1);
  build_map(&x,4,AIR_MUL,0,0);
  assert(widened(&x,&(AirFunction){0}));
#if defined(__linux__) && defined(__x86_64__)
  if (real & AIR_CPU_SSE4_1) differential(&x,4,64,0,256,512,0,1);
#endif
  /* Simulated AVX2: the 32-byte path is selected and compiles even on a host
   * without AVX2. Execution runs only when the real CPU/OS supports it. */
  air_cpu_features_override(AIR_CPU_SSE2|AIR_CPU_AVX|AIR_CPU_AVX2);
  build_fill(&x,4,0,0x5a); assert(wide_compiles(&x,AIR_CPU_SSE2|AIR_CPU_AVX|AIR_CPU_AVX2));
  build_map(&x,4,AIR_XOR,0,0); assert(wide_compiles(&x,AIR_CPU_SSE2|AIR_CPU_AVX|AIR_CPU_AVX2));
  build_reduce(&x,8,0,1); assert(wide_compiles(&x,AIR_CPU_SSE2|AIR_CPU_AVX|AIR_CPU_AVX2));
  build_fill(&x,4,0,0x5a); assert(!wide_compiles(&x,AIR_CPU_SSE2));
  /* -march is a knob: explicit generic stays 128-bit even on AVX2 hardware,
   * explicit native allows the 32-byte path. */
  {
    AirFunction wg={0}, wn={0};
    build_fill(&x,4,0,0x5a);
    x.f.march_explicit=1; x.f.target_features=0;
    assert(air_vectorize_counted_loop(&x.f,&wg,AIR_TARGET_X64_SYSV));
    unsigned g=0; for(unsigned i=0;i<wg.nv;i++) g+=wg.v[i].op==AIR_V256_LANE_MEM || (wg.v[i].op==AIR_V128_STORE && air_val_vec_bytes(&wg.v[i])==32u);
    assert(g==0);
    /* AVX2 target bits alone do not authorize AVX encodings. */
    x.f.target_features=AIR_FEATURE_AVX2|AIR_FEATURE_SSE4_1;
    assert(!x.f.use_avx);
    AirFunction veto={0};
    assert(air_vectorize_counted_loop(&x.f,&veto,AIR_TARGET_X64_SYSV));
    for(unsigned i=0;i<veto.nv;i++) assert(veto.v[i].op!=AIR_V256_LANE_MEM && !(veto.v[i].op==AIR_V128_STORE && air_val_vec_bytes(&veto.v[i])==32u));
    air_vectorize_dispose(&x.f,&veto);
    test_x64_features(&x,AIR_FEATURE_AVX2|AIR_FEATURE_SSE4_1);
    assert(air_vectorize_counted_loop(&x.f,&wn,AIR_TARGET_X64_SYSV));
    unsigned q=0; for(unsigned i=0;i<wn.nv;i++) q+=wn.v[i].op==AIR_V256_LANE_MEM || (wn.v[i].op==AIR_V128_STORE && air_val_vec_bytes(&wn.v[i])==32u);
    assert(q>0);
    free(wg.v); free(wg.block); free(wn.v); free(wn.block);
  }
#if defined(__linux__) && defined(__x86_64__)
  if (real & AIR_CPU_AVX2) {
    build_fill(&x,4,0,0x5a); test_x64_features(&x,x.f.target_features); differential(&x,4,64,0,64,128,0,1);
    build_map(&x,4,AIR_XOR,0,0); test_x64_features(&x,x.f.target_features); differential(&x,4,64,0,256,512,0,1);
    build_reduce(&x,8,0,1); test_x64_features(&x,x.f.target_features); differential(&x,8,64,0,64,128,0,1);
    build_reduce(&x,4,1,2); test_x64_features(&x,x.f.target_features); differential(&x,4,64,0,64,128,0,1);
    build_reduce(&x,4,1,3); test_x64_features(&x,x.f.target_features); differential(&x,4,64,0,64,128,0,1);
    build_reduce(&x,4,0,1); test_x64_features(&x,x.f.target_features); differential(&x,4,64,0,64,128,0,1);
    build_any_all(&x,4,1,0); test_x64_features(&x,x.f.target_features); differential_mask(&x,4,64,0x41,0,UINT64_MAX,1,1);
    build_any_all(&x,4,0,0); test_x64_features(&x,x.f.target_features); differential_mask(&x,4,64,0x41,0,UINT64_MAX,1,1);
    build_search(&x,4,0); test_x64_features(&x,x.f.target_features); differential_mask(&x,4,64,0x41,0,17,0,1);
  }
#endif
  test_vplan_lite(real);
  /* Verify PGO block_counts & branch_prob preservation across VPlan cloning. */
  {
    build_map(&x, 4, AIR_ADD, 0, 0);
    uint32_t orig_bc[16] = {0};
    uint16_t orig_bp[16] = {0};
    assert(x.f.nb <= 16);
    for (unsigned k = 0; k < x.f.nb; k++) {
      orig_bc[k] = (k == 0 || k + 1 == x.f.nb) ? 10u : 10000u;
      orig_bp[k] = 50000u;
    }
    x.f.block_counts = orig_bc;
    x.f.branch_prob = orig_bp;
    AirFunction wp = {0};
    assert(air_vectorize_counted_loop(&x.f, &wp, AIR_TARGET_X64_SYSV));
    assert(wp.block_counts != NULL && wp.block_counts != orig_bc);
    assert(wp.branch_prob != NULL && wp.branch_prob != orig_bp);
    /* Entry & exit blocks keep exact original counts; synthesized vector loop
     * gets non-zero derived weight > capped scalar tail. */
    assert(wp.block_counts[0] == 10u);
    assert(wp.block_counts[wp.nb - 1] == 10u);
    unsigned hot_vec = 0;
    for (unsigned k = 1; k + 1 < wp.nb; k++)
      if (wp.block[k].exit == AIR_JNZ && wp.block[k].target == k && wp.block_counts[k] > 0)
        hot_vec++;
    assert(hot_vec >= 1);
    air_vectorize_dispose(&x.f, &wp);
  }
  air_cpu_features_override(real);
  puts("counted-loop vectorization passed");
  return 0;
}
