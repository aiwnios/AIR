/* Validation and physical-only timing of the custom jump ABI unroller.
 * The reference is independent C, not another path through the emitter. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/air.h"
#include "air/e2k.h"
#include "air/sort.h"
#include "../src/e2k_decode.h"
#if defined(__e2k__) || defined(__e2k)
#define NATIVE 1
#include "../src/e2k_bridge.h"
#include <sys/mman.h>
#else
#define NATIVE 0
#endif
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void fail(int line,const char *expr) {
  fprintf(stderr,"%s:%d: %s\n",__FILE__,line,expr);
  exit(1);
}
#define CHECK(x) do { if (!(x)) fail(__LINE__,#x); } while (0)
enum { PAGE=4096, VALUES=128, BLOCKS=4, DATA=2052, SAMPLES=9 };
typedef enum { DO_WHILE, FOR_TEST_AFTER, FOR_TEST_BEFORE } Shape;
typedef enum { REDUCE, DEPENDENT, ORDERED_MEMORY, INVALID_UPDATE } Kind;
typedef struct {
  AirFunction f;
  AirValue v[VALUES];
  AirBlock b[BLOCKS];
  int block_lines[BLOCKS];
  AirVar vars[2];
  uint8_t abi[4];
} Builder;
typedef struct {
  AirMachineCode mc;
  AirE2kStats stats;
  uint32_t offsets[BLOCKS+1];
  unsigned rx, branches, body_branches, loop_packets, loop_slots, loop_nops;
#if NATIVE
  void *allocation, *entry;
  size_t allocation_size;
#endif
} Image;

static unsigned put(Builder *b, AirValue v) {
  unsigned i = b->f.nv++;
  CHECK(i < VALUES);
  v.line=100+(int)i;
  b->v[i]=v;
  return i;
}
static unsigned op(Builder *b, AirOp code, unsigned a, unsigned d) {
  return put(b,(AirValue){.op=code,.type=AIR_U64,.a=a,.b=d});
}
static unsigned imm(Builder *b, uint64_t n) {
  return put(b,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=n});
}
static unsigned arg(Builder *b, unsigned n) {
  return put(b,(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=n});
}
static unsigned get(Builder *b, unsigned n) {
  return put(b,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=n});
}
static unsigned frame(Builder *b, int off) {
  return put(b,(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)(int64_t)off});
}
static unsigned load_frame(Builder *b, int off) {
  return put(b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=frame(b,off),.aux=8});
}
static void store_frame(Builder *b, int off, unsigned v, int width) {
  put(b,(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=frame(b,off),.b=v,.aux=width});
}
static void set(Builder *b, unsigned n, unsigned v) {
  put(b,(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=n,.a=v});
}
static unsigned cmp(Builder *b, AirCc cc, unsigned a, unsigned d) {
  return put(b,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=a,.b=d,.aux=cc});
}
static unsigned equation(Builder *b, unsigned i, unsigned state, Kind kind) {
  unsigned p=op(b,AIR_MUL,i,imm(b,31)),
           q=op(b,AIR_MUL,op(b,AIR_XOR,i,imm(b,257)),imm(b,73));
  if (kind==DEPENDENT) p=op(b,AIR_MUL,p,state);
  return op(b,AIR_ADD,state,op(b,AIR_XOR,p,q));
}
static unsigned body(Builder *b, Kind kind) {
  unsigned i=get(b,0), state=get(b,1);
  unsigned v;
  if (kind==ORDERED_MEMORY) {
    /* A store to a[i+1] is read by the next iteration. All strides are
     * in bytes only after the guest's exact modulo-2^64 shift. */
    unsigned ptr=arg(b,3), off=op(b,AIR_SHL,i,imm(b,3));
    unsigned addr=op(b,AIR_ADD,ptr,off);
    unsigned curr=put(b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=addr,.aux=8});
    unsigned nextaddr=op(b,AIR_ADD,addr,imm(b,8));
    unsigned next=put(b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=nextaddr,.aux=8});
    v=op(b,AIR_ADD,curr,op(b,AIR_XOR,next,i));
    put(b,(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=nextaddr,.b=v,.aux=8});
    v=op(b,AIR_ADD,state,v);
  } else v=equation(b,i,state,kind);
  set(b,1,v);
  unsigned after=op(b,AIR_ADD,i,imm(b,kind==INVALID_UPDATE?2:1));
  set(b,0,after);
  return after;
}
static void close(Builder *b, AirExit how, unsigned target, unsigned result) {
  unsigned k=b->f.nb++;
  CHECK(k < BLOCKS);
  b->f.block_lines=b->block_lines;
  b->block_lines[k]=300+(int)k;
  b->b[k]=(AirBlock){.start=k?b->b[k-1].end:0,.end=b->f.nv,
                     .result=result,.target=target,.exit=how};
}
static void make(Builder *b, Shape shape, Kind kind, unsigned sign) {
  memset(b,0,sizeof *b);
  b->f=(AirFunction){.v=b->v,.block=b->b,.nv=0,.vcap=VALUES,.bcap=BLOCKS,
      .vars=b->vars,.nvars=2,.varcap=2,.param_f64=b->abi,.argc=4,.param_cap=4};
  b->vars[0].type=b->vars[1].type=AIR_U64;
  set(b,0,arg(b,0));
  set(b,1,arg(b,2));
  close(b,AIR_NEXT,0,0);
  if (shape==DO_WHILE) {
    unsigned after=body(b,kind);
    close(b,AIR_JNZ,1,cmp(b,sign?AIR_CC_SLT:AIR_CC_ULT,arg(b,1),after));
    /* Invert a swapped ordered literal: equivalent to after < end, but
     * exercise the usual HolyC wrapper on the branch result. */
    AirValue *cv=b->v+b->b[1].result;
    cv->aux=sign?AIR_CC_SGT:AIR_CC_UGT;
  } else if (shape==FOR_TEST_AFTER) {
    b->b[0].exit=AIR_JMP;
    b->b[0].target=2;
    body(b,kind);
    close(b,AIR_NEXT,0,0);
    close(b,AIR_JNZ,1,cmp(b,sign?AIR_CC_SLT:AIR_CC_ULT,get(b,0),arg(b,1)));
  } else {
    unsigned pass=cmp(b,sign?AIR_CC_SLT:AIR_CC_ULT,get(b,0),arg(b,1));
    close(b,AIR_JNZ,3,put(b,(AirValue){.op=AIR_ZERO,.type=AIR_BOOL,.a=pass}));
    body(b,kind);
    close(b,AIR_JMP,1,0);
  }
  unsigned i=get(b,0), sum=get(b,1);
  close(b,AIR_RET,0,op(b,AIR_XOR,i,sum));
}

static void frame_body(Builder *b, unsigned overlap) {
  unsigned i=load_frame(b,-8), state=load_frame(b,-24);
  store_frame(b,-24,equation(b,i,state,REDUCE),8);
  /* A potentially overlapping four-byte store must reject too. Storing
   * the existing lower word keeps this test's control path bounded. */
  if (overlap) store_frame(b,-16,load_frame(b,-16),4);
  store_frame(b,-8,op(b,AIR_ADD,i,imm(b,1)),8);
}
static void make_frame(Builder *b, Shape shape, unsigned sign, unsigned overlap) {
  memset(b,0,sizeof *b);
  b->f=(AirFunction){.v=b->v,.block=b->b,.vcap=VALUES,.bcap=BLOCKS,
      .frame_size=24,.param_f64=b->abi,.argc=3,.param_cap=4};
  store_frame(b,-8,arg(b,0),8);
  store_frame(b,-16,arg(b,1),8);
  store_frame(b,-24,arg(b,2),8);
  close(b,AIR_NEXT,0,0);
  if (shape==DO_WHILE) {
    frame_body(b,overlap);
    close(b,AIR_JNZ,1,cmp(b,sign?AIR_CC_SLT:AIR_CC_ULT,load_frame(b,-8),load_frame(b,-16)));
  } else {
    unsigned pass=cmp(b,sign?AIR_CC_SLT:AIR_CC_ULT,load_frame(b,-8),load_frame(b,-16));
    close(b,AIR_JNZ,3,put(b,(AirValue){.op=AIR_ZERO,.type=AIR_BOOL,.a=pass}));
    frame_body(b,overlap);
    close(b,AIR_JMP,1,0);
  }
  close(b,AIR_RET,0,op(b,AIR_XOR,load_frame(b,-8),load_frame(b,-24)));
}

static unsigned bits(uint64_t u) {
  unsigned n=0;
  for (;u;u&=u-1) ++n;
  return n;
}
static uint64_t observe_packet(const Image *im, unsigned pc, uint64_t *d) {
  size_t len=air_e2k_decode(im->mc.bytes+pc,im->mc.size-pc,d);
  CHECK(len && pc+len<=im->mc.size);
  CHECK(!(d[AIR_E2K_DEC_FLAGS]&(AIR_E2K_D_CALL|AIR_E2K_D_RETURN|AIR_E2K_D_UNKNOWN)));
  if (d[AIR_E2K_DEC_FLAGS]&(AIR_E2K_D_DISP|AIR_E2K_D_IBRANCH)) {
    int64_t dest=(int64_t)pc+(int64_t)d[AIR_E2K_DEC_DELTA];
    CHECK(dest>=0 && (uint64_t)dest<im->mc.size);
    unsigned page=(im->rx+(unsigned)dest)&(PAGE-1);
    CHECK(page<0xdc0 || (page>=0xe00 && page<0xee0));
  }
  return len;
}

/* Numeric CTPR2 identifies the prepared self-loop, not the gateway return.
 * For the scalar shape use the original block map and known next block. */
static void inspect(Image *im, Shape shape, unsigned nb, Kind kind) {
  unsigned wide=UINT32_MAX, expected_memory=0, mem=0;
  unsigned scalar=im->offsets[shape==FOR_TEST_BEFORE?2:1];
  for (unsigned pc=0;pc<im->mc.size;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    unsigned len=(unsigned)observe_packet(im,pc,d);
    uint64_t flags=d[AIR_E2K_DEC_FLAGS];
    if (flags&(AIR_E2K_D_CT|AIR_E2K_D_IBRANCH)) ++im->branches;
    if (im->stats.unroll_factor && (flags&AIR_E2K_D_DISP) &&
        d[AIR_E2K_DEC_PREP]==2 && pc>=im->offsets[nb-1])
      wide=pc+(unsigned)d[AIR_E2K_DEC_DELTA];
    if (!im->stats.unroll_factor && pc==scalar && (flags&AIR_E2K_D_DISP) &&
        d[AIR_E2K_DEC_PREP]==2)
      scalar=pc+(unsigned)d[AIR_E2K_DEC_DELTA]; /* Exclude one-time prepared CT. */
    pc+=len;
  }
  unsigned from=scalar, to=im->offsets[nb-1];
  if (im->stats.unroll_exact_iterations) {
    expected_memory=kind==ORDERED_MEMORY?3*im->stats.unroll_exact_iterations:0;
  } else if (im->stats.unroll_factor) {
    CHECK(wide!=UINT32_MAX);
    from=wide;
    to=(unsigned)im->mc.size;
    expected_memory=kind==ORDERED_MEMORY?3*im->stats.unroll_factor:0;
  }
  CHECK(from<to);
  for (unsigned pc=from;pc<to;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    unsigned len=(unsigned)observe_packet(im,pc,d);
    ++im->loop_packets;
    im->loop_slots+=bits(d[AIR_E2K_DEC_CHANNELS]);
    im->loop_nops+=(unsigned)d[AIR_E2K_DEC_NOPS];
    if (d[AIR_E2K_DEC_FLAGS]&(AIR_E2K_D_CT|AIR_E2K_D_IBRANCH)) ++im->body_branches;
    if (im->stats.unroll_factor) {
      unsigned in_packet=0;
      for (unsigned c=0;c<6;++c) {
        uint64_t attr=d[AIR_E2K_DEC_HEADER+c*AIR_E2K_DEC_STRIDE+AIR_E2K_DEC_ATTR];
        if (!(attr&(AIR_E2K_D_STORE|AIR_E2K_D_LOAD))) continue;
        CHECK(mem<expected_memory && (attr&(AIR_E2K_D_STORE|AIR_E2K_D_LOAD))==
              (mem%3==2 ? AIR_E2K_D_STORE : AIR_E2K_D_LOAD));
        ++mem;
        ++in_packet;
      }
      CHECK(in_packet<=1);
      if ((d[AIR_E2K_DEC_FLAGS]&AIR_E2K_D_CT) && d[AIR_E2K_DEC_CT]==2) break;
    }
    pc+=len;
  }
  CHECK(mem==expected_memory);
  if (im->stats.unroll_factor)
    CHECK(im->loop_packets==im->stats.unroll_body_packets &&
          im->loop_slots==im->stats.unroll_body_alu_slots &&
          im->loop_nops==im->stats.unroll_body_nop_cycles);
}

static void build_trip(Image *im, Shape shape, Kind kind, unsigned sign, unsigned factor,
                       unsigned rx, int inspect_code, unsigned fixed, uint64_t first) {
  Builder b;
  make(&b,shape,kind,sign);
  if (fixed) {
    CHECK(shape==DO_WHILE);
    b.v[0].op=AIR_IMM; b.v[0].imm=first;
    AirValue *end=b.v+b.v[b.b[1].result].a;
    CHECK(end->op==AIR_ARG && end->imm==1);
    end->op=AIR_IMM; end->imm=first+fixed;
  }
  im->rx=rx;
  AirE2kBlockMap map={im->offsets,BLOCKS};
  AirCompileError detail={0};
  im->offsets[b.f.nb]=UINT32_C(0x9a010777);
  b.f.e2k_code_page_offset=(uint16_t)rx;
  b.f.e2k_unroll_factor=(uint8_t)factor;
  b.f.e2k_stats=&im->stats;
  b.f.e2k_blocks=&map;
  if (!air_compile_detailed(AIR_TARGET_E2K,&b.f,&im->mc,NULL,&detail)) {
    fprintf(stderr,"shape=%u kind=%u sign=%u factor=%u: %s line %u\n",
            shape,kind,sign,factor,detail.message,detail.line);
    exit(1);
  }
  CHECK(!detail.message && !detail.line && im->offsets[b.f.nb]==UINT32_C(0x9a010777));
  unsigned expected=kind!=INVALID_UPDATE && (factor==2 || factor==4)?factor:0;
  if (factor==AIR_E2K_UNROLL_EXACT2 && kind==REDUCE && fixed==2) expected=2;
  if (factor==AIR_E2K_UNROLL_EXACT4 && kind==REDUCE && fixed==4) expected=4;
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (factor==AIR_E2K_UNROLL_JIT_SMALL && kind==REDUCE && fixed==2 && b.f.nv<=48) expected=2;
#endif
  if (im->stats.unroll_factor!=expected)
    fprintf(stderr, "shape=%u kind=%u sign=%u policy=%u fixed=%u expected=%u actual=%u\n",
            shape,kind,sign,factor,fixed,expected,im->stats.unroll_factor);
  CHECK(im->stats.unroll_factor==expected);
  CHECK(im->stats.unroll_exact_iterations==(expected && fixed<=expected?fixed:0));
  if (inspect_code) inspect(im,shape,b.f.nb,kind);
}
static void build(Image *im, Shape shape, Kind kind, unsigned sign, unsigned factor,
                  unsigned rx, int inspect_code) {
  build_trip(im,shape,kind,sign,factor,rx,inspect_code,0,0);
}

#if NATIVE
static _Alignas(16) uint8_t stack[1<<18];
static unsigned checks;
static void install(Image *im) {
  im->allocation_size=im->mc.size+im->rx;
  im->allocation=mmap(NULL,im->allocation_size,PROT_READ|PROT_WRITE|PROT_EXEC,
                      MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  CHECK(im->allocation!=MAP_FAILED);
  im->entry=(uint8_t*)im->allocation+im->rx;
  memcpy(im->entry,im->mc.bytes,im->mc.size);
  __builtin___clear_cache(im->entry,(char*)im->entry+im->mc.size);
}
static uint64_t invoke(Image *im, const uint64_t in[4]) {
  AirE2kEntry e;
  int64_t bits[4];
  memcpy(bits,in,sizeof bits);
  CHECK(air_e2k_entry_begin(&e,air_e2k_thread(),(uintptr_t)im->entry,
    (uintptr_t)(stack+sizeof stack),0,(uintptr_t)air_e2k_guest_leave,4,bits));
  uint64_t r=(uint64_t)air_e2k_gateway(&e);
  CHECK(air_e2k_entry_end(&e)==AIR_E2K_ENTRY_DONE);
  return r;
}
static void uninstall(Image *im) { CHECK(!munmap(im->allocation,im->allocation_size)); }
static int lt(uint64_t i,uint64_t limit,unsigned sign) {
  uint64_t mask=sign?UINT64_C(1)<<63:0;
  return (i^mask)<(limit^mask);
}
static uint64_t reference(Shape shape, Kind kind, unsigned sign,
                          const uint64_t in[4], uint64_t *array) {
  uint64_t i=in[0], state=in[2];
  unsigned guard=0;
  if (shape==DO_WHILE || lt(i,in[1],sign)) do {
    CHECK(++guard<=DATA-2);
    if (kind==ORDERED_MEMORY) {
      CHECK(i<DATA-2);
      array[i+1]=array[i]+(array[i+1]^i);
      state+=array[i+1];
    } else {
      uint64_t x=i*31;
      if (kind==DEPENDENT) x*=state;
      state+=x^((i^257)*73);
    }
    i+=kind==INVALID_UPDATE?2:1;
  } while (lt(i,in[1],sign));
  return state^i;
}
static void trial(Image *im, Shape shape, Kind kind, unsigned sign,
                   uint64_t first, uint64_t end, uint64_t key) {
  uint64_t a[DATA], b[DATA];
  uint64_t in[4]={first,end,key,0};
  if (kind==ORDERED_MEMORY && (shape==DO_WHILE || lt(first,end,sign))) {
    for (unsigned i=0;i<DATA;++i) a[i]=b[i]=(i+key)*UINT64_C(0x9489c421c8);
    in[3]=(uintptr_t)a;
  }
  uint64_t ref=reference(shape,kind,sign,in,b), got=invoke(im,in);
  if (ref!=got) {
    fprintf(stderr,"factor=%u shape=%u kind=%u signed=%u first=%"PRIx64
       " end=%"PRIx64" expected=%"PRIx64" got=%"PRIx64"\n",
       im->stats.unroll_factor,shape,kind,sign,first,end,ref,got);
    exit(1);
  }
  if (in[3]) CHECK(!memcmp(a,b,sizeof a));
  ++checks;
}

static uint64_t ns(void) {
  struct timespec t;
  CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW,&t));
  return (uint64_t)t.tv_sec*UINT64_C(1000000000)+(uint64_t)t.tv_nsec;
}
static uint64_t cycles(void) {
  uint64_t n;
  __asm__ volatile ("rrd %%clkr, %0" : "=r"(n) :: "memory");
  return n;
}
static int by_u64(const void *a,const void *b) {
  uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;
  return (x>y)-(x<y);
}
static inline int u64_less(uint64_t a,uint64_t b) { return by_u64(&a, &b) < 0; }
AIR_DEFINE_SORT(u64_sort, uint64_t, u64_less)
static void measure(unsigned factor, unsigned fixed) {
  uint64_t input[4]={0,0,UINT64_C(0x671f0385cb),0};
  static uint64_t a[DATA], expected[DATA];
  puts("factor,kind,n,cold_ns,hot_ticks_per_i,compile_ns,bytes,packets,slots,branches,"
       "body_packets,body_slots,body_nops,body_branches,gprs,frame,spill_slots,exact");
  for (Kind k=REDUCE;k<=ORDERED_MEMORY;++k) {
    Image im={0};
    build_trip(&im,DO_WHILE,k,0,factor,0,1,fixed,0);
    install(&im);
    input[3]=(uintptr_t)a;
    uint64_t compile_seq[SAMPLES];
    for (unsigned j=0;j<SAMPLES;++j) {
      uint64_t begin=ns();
      for (unsigned n=0;n<64;++n) {
        Image fresh={0};
        build_trip(&fresh,DO_WHILE,k,0,factor,0,0,fixed,0);
        air_machine_code_dispose(&fresh.mc);
      }
      compile_seq[j]=(ns()-begin)/64;
    }
    u64_sort(compile_seq,SAMPLES);
    const unsigned span[]={1,4,8,16,64,256,1024,2048};
    for (unsigned q=0;q<sizeof span/sizeof span[0];++q) {
      input[1]=fixed?fixed:span[q];
      uint64_t hot[SAMPLES],cold[SAMPLES];
      /* Fresh mappings are a cold-JIT control, not a proved cache flush.
       * No instrumentation runs inside guest code. */
      for (unsigned j=0;j<SAMPLES;++j) {
        Image fresh=im;
        install(&fresh);
        for (unsigned i=0;i<=input[1];++i) a[i]=expected[i]=i+j;
        uint64_t want=reference(DO_WHILE,k,0,input,expected);
        uint64_t begin=ns();
        uint64_t observed=invoke(&fresh,input);
        cold[j]=ns()-begin;
        CHECK(observed==want);
        if (k==ORDERED_MEMORY) CHECK(!memcmp(a,expected,8*(input[1]+1)));
        uninstall(&fresh);
        for (unsigned i=0;i<4;++i) (void)invoke(&im,input);
        unsigned repeats=4096/(input[1]<16?16:(unsigned)input[1]);
        uint64_t tick=cycles();
        for (unsigned i=0;i<repeats;++i) (void)invoke(&im,input);
        hot[j]=cycles()-tick;
      }
      u64_sort(hot,SAMPLES);
      u64_sort(cold,SAMPLES);
      double each=hot[SAMPLES/2]/(double)((4096/(input[1]<16?16:input[1]))*input[1]);
      printf("%u,%u,%u,%"PRIu64",%.3f,%"PRIu64",%zu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
        factor,k,(unsigned)input[1],cold[SAMPLES/2],each,compile_seq[SAMPLES/2],im.mc.size,
        im.stats.packet_count,im.stats.alu_slots,im.branches,im.loop_packets,im.loop_slots,
        im.loop_nops,im.body_branches,im.stats.window_gprs,im.stats.frame_bytes,
        im.stats.spill_slots,im.stats.unroll_exact_iterations);
      if (fixed) break;
    }
    uninstall(&im);
    air_machine_code_dispose(&im.mc);
  }
}
#endif

int main(int argc,char **argv) {
  if (argc!=1) {
#if NATIVE
    CHECK((argc==3 || argc==4) && !strcmp(argv[1],"--measure") &&
          (!strcmp(argv[2],"0") || !strcmp(argv[2],"2") || !strcmp(argv[2],"4") ||
           (!strcmp(argv[2],"exact2") || !strcmp(argv[2],"exact4"))));
    CHECK(argc==3 || !strcmp(argv[3],"2") || !strcmp(argv[3],"4"));
    measure(!strcmp(argv[2],"exact2")?AIR_E2K_UNROLL_EXACT2:
            !strcmp(argv[2],"exact4")?AIR_E2K_UNROLL_EXACT4:(unsigned)(argv[2][0]-'0'),
            argc==3?0u:(unsigned)(argv[3][0]-'0'));
    return 0;
#else
    (void)argv; fprintf(stderr,"timing requires physical e2k, never host or QEMU\n");
    return 2;
#endif
  }
  unsigned count=0;
  for (Shape s=DO_WHILE;s<=FOR_TEST_BEFORE;++s) for (Kind k=REDUCE;k<=INVALID_UPDATE;++k)
    for (unsigned sign=0;sign<=1;++sign) for (unsigned o=0;o<3;++o) {
      unsigned rx=o==0 ? 0 : o==1 ? 0xdb0 : 0xed8;
      Image baseline={0};
      build(&baseline,s,k,sign,0,rx,1);
      for (unsigned f=0;f<=8;f+= f==4 ? 4 : 2) {
        Image im={0};
        build(&im,s,k,sign,f,rx,1);
        if (k==INVALID_UPDATE || f==0 || f==8) {
          CHECK(im.mc.size==baseline.mc.size && !memcmp(im.mc.bytes,baseline.mc.bytes,im.mc.size));
          CHECK(!memcmp(im.offsets,baseline.offsets,sizeof im.offsets));
        }
#if NATIVE
        install(&im);
        for (unsigned n=0;n<36;++n) {
          unsigned i=n%3;
          trial(&im,s,k,sign,i,i+n,n*UINT64_C(0xf345fdb8417)+13);
        }
        trial(&im,s,k,sign,5,2,1234);
        if (k==REDUCE || k==DEPENDENT) {
          uint64_t boundary=sign?UINT64_C(0x8000000000000000):0;
          trial(&im,s,k,sign,boundary-1,boundary+5,7384);
          trial(&im,s,k,sign,boundary-20,boundary-1,2445);
          trial(&im,s,k,sign,boundary,boundary+5,8896);
          if (sign) trial(&im,s,k,sign,(uint64_t)-8,5,2285);
        }
        uninstall(&im);
#endif
        ++count;
        air_machine_code_dispose(&im.mc);
      }
      air_machine_code_dispose(&baseline.mc);
    }
  const unsigned policies[] = {0, 2, 4, AIR_E2K_UNROLL_EXACT2, AIR_E2K_UNROLL_EXACT4
#if AIR_EXPERIMENTAL_E2K_PACKED
    , AIR_E2K_UNROLL_JIT_SMALL
#endif
  };
  for (Kind k=REDUCE;k<=ORDERED_MEMORY;++k) for (unsigned n=1;n<=4;++n)
    for (unsigned p=0;p<sizeof(policies)/sizeof(*policies);++p)
    for (unsigned sign=0;sign<=1;++sign) {
      unsigned f=policies[p];
      if ((f==2 || f==4) && f<n) continue; /* Distinct dynamic-factor control. */
      Image im={0};
      uint64_t first=(sign && k!=ORDERED_MEMORY)?UINT64_C(0x7ffffffffffffff8):3;
      build_trip(&im,DO_WHILE,k,sign,f,0,1,n,first);
#if NATIVE
      install(&im);
      for (unsigned seed=0;seed<13;++seed) trial(&im,DO_WHILE,k,sign,first,first+n,seed*97u);
      uninstall(&im);
#endif
      ++count;
      air_machine_code_dispose(&im.mc);
    }
  for (Shape s=DO_WHILE;s<=FOR_TEST_BEFORE;s+=2) for (unsigned f=0;f<=4;f+=2)
    for (unsigned sign=0;sign<=1;++sign) for (unsigned overlap=0;overlap<=1;++overlap) {
      Builder in;
      Image im={0};
      make_frame(&in,s,sign,overlap);
      in.f.e2k_stats=&im.stats;
      in.f.e2k_unroll_factor=(uint8_t)f;
      CHECK(air_compile_detailed(AIR_TARGET_E2K,&in.f,&im.mc,NULL,NULL));
      CHECK(im.stats.unroll_factor==(overlap?0:f));
#if NATIVE
      install(&im);
      for (unsigned n=0;n<36;++n) trial(&im,s,REDUCE,sign,n%3,n%3+n,n+86743);
      uninstall(&im);
#endif
      ++count;
      air_machine_code_dispose(&im.mc);
    }
#if AIR_EXPERIMENTAL_E2K_PACKED
  for (unsigned variant=0;variant<3;++variant) {
    Builder b;
    Image im={0},plain={0};
    make(&b,DO_WHILE,REDUCE,0);
    if (variant) {
      b.v[0].op=AIR_IMM; b.v[0].imm=3;
      AirValue *end=b.v+b.v[b.b[1].result].a;
      CHECK(end->op==AIR_ARG && end->imm==1);
      end->op=AIR_IMM; end->imm=5;
    }
    if (variant==1) b.f.is_aot=1;
    if (variant==2) {
      /* The padded tail block is deliberately unreachable. Keep it so the
       * JIT_SMALL size gate - not the unreachable-block cleanup policy - is
       * what this variant measures. */
      b.f.x64_opt_flags|=AIR_X64_OPT_NO_CFG_CLEANUP;
      while (b.f.nv<=48) put(&b,(AirValue){.op=AIR_NOP});
      close(&b,AIR_RET,0,imm(&b,0));
    }
    CHECK(air_compile_detailed(AIR_TARGET_E2K,&b.f,&plain.mc,NULL,NULL));
    b.f.e2k_unroll_factor=AIR_E2K_UNROLL_JIT_SMALL;
    b.f.e2k_stats=&im.stats;
    CHECK(air_compile_detailed(AIR_TARGET_E2K,&b.f,&im.mc,NULL,NULL));
    CHECK(!im.stats.unroll_factor && im.mc.size==plain.mc.size &&
          !memcmp(im.mc.bytes,plain.mc.bytes,im.mc.size));
    ++count;
    air_machine_code_dispose(&im.mc);
    air_machine_code_dispose(&plain.mc);
  }
#endif
  printf("e2k unroll: %u exact images",count);
#if NATIVE
  printf(", %u guest/reference calls",checks);
#endif
  puts(" passed");
  return 0;
}
