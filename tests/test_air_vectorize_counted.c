/* Differential tests for the opt-in counted-loop vectorizer. */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_vectorize_counted.h"
#include "air/cpu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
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
           w->v[i].op==AIR_V256_LANE_MEM || w->v[i].op==AIR_X64_V128_CMP ||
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
  for (unsigned i=0;i<w.nv;i++) v256 += w.v[i].op==AIR_V256_LANE_MEM;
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
        int n=air_arity(x.v[j].op);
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

int main(void) {
  Fx x;
  ordinary_signed_bounds();
  unsigned real = air_cpu_features();
  build_two_fills(&x);
  {
    AirCvPolicy one = {4,4096,1,4096}, many = {4,4096,4,8192};
    AirFunction w1={0}, w2={0};
    assert(air_vectorize_counted_loop_policy(&x.f,&w1,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2,&one));
    assert(air_vectorize_counted_loop_policy(&x.f,&w2,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2,&many));
    unsigned c1=0,c2=0;
    for(unsigned i=0;i<w1.nv;i++) c1 += w1.v[i].op==AIR_V128_BIN_MEM;
    for(unsigned i=0;i<w2.nv;i++) c2 += w2.v[i].op==AIR_V128_BIN_MEM;
    assert(c1 == 4 && c2 == 8); /* one unrolled fill per loop */
    free(w1.v); free(w1.block); free(w2.v); free(w2.block);
  }
  /* The main suite always exercises the SSE2 fallback. */
  air_cpu_features_override(AIR_CPU_SSE2);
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
    static const uint8_t restrict_args[5]={1,1,1,0,0};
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
  { uint8_t saved=x.f.target_features; x.f.target_features=0;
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
  /* Bitwise shapes stay target independent and compile for AArch64 too;
   * lane arithmetic is x86-64-only in this first version. */
  {
    AirMachineCode code={0};
    build_fill(&x,4,0,0x5a);
    assert(air_compile_copy(AIR_TARGET_AARCH64,&x.f,&code));
    air_machine_code_dispose(&code);
    build_map(&x,4,AIR_XOR,0,0);
    assert(air_compile_copy(AIR_TARGET_AARCH64,&x.f,&code));
    air_machine_code_dispose(&code);
    build_reduce(&x,8,0,0);
    assert(air_compile_copy(AIR_TARGET_AARCH64,&x.f,&code));
    air_machine_code_dispose(&code);
    build_map(&x,8,AIR_ADD,0,0);
    assert(!air_vectorize_counted_loop(&x.f,&(AirFunction){0},AIR_TARGET_AARCH64));
    /* Wasm reports SIMD128 as a target contract, never from host probing. */
    build_fill(&x,4,0,0x5a);
    air_cpu_features_override(0);
    AirFunction ww={0};
    assert(air_vectorize_counted_loop(&x.f,&ww,AIR_TARGET_WASM64));
    free(ww.v); free(ww.block);
    AirMachineCode wcode={0};
    assert(air_compile_copy(AIR_TARGET_WASM64,&x.f,&wcode));
    air_machine_code_dispose(&wcode);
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
    unsigned g=0; for(unsigned i=0;i<wg.nv;i++) g+=wg.v[i].op==AIR_V256_LANE_MEM;
    assert(g==0);
    x.f.target_features=AIR_FEATURE_AVX2|AIR_FEATURE_SSE4_1;
    assert(air_vectorize_counted_loop(&x.f,&wn,AIR_TARGET_X64_SYSV));
    unsigned q=0; for(unsigned i=0;i<wn.nv;i++) q+=wn.v[i].op==AIR_V256_LANE_MEM;
    assert(q>0);
    free(wg.v); free(wg.block); free(wn.v); free(wn.block);
  }
#if defined(__linux__) && defined(__x86_64__)
  if (real & AIR_CPU_AVX2) {
    build_fill(&x,4,0,0x5a); differential(&x,4,64,0,64,128,0,1);
    build_map(&x,4,AIR_XOR,0,0); differential(&x,4,64,0,256,512,0,1);
    build_reduce(&x,8,0,1); differential(&x,8,64,0,64,128,0,1);
    build_reduce(&x,4,1,2); differential(&x,4,64,0,64,128,0,1);
    build_reduce(&x,4,1,3); differential(&x,4,64,0,64,128,0,1);
    build_reduce(&x,4,0,1); differential(&x,4,64,0,64,128,0,1);
    build_any_all(&x,4,1,0); differential_mask(&x,4,64,0x41,0,UINT64_MAX,1,1);
    build_any_all(&x,4,0,0); differential_mask(&x,4,64,0x41,0,UINT64_MAX,1,1);
    build_search(&x,4,0); differential_mask(&x,4,64,0x41,0,17,0,1);
  }
#endif
  air_cpu_features_override(real);
  puts("counted-loop vectorization passed");
  return 0;
}
