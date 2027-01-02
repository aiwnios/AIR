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
typedef enum { ALU_JOIN, LOOP, FP_JOIN, PARTIAL, ESCAPE, UNDEF_JOIN,
               MIXED, OUTSIDE_READ, JIT, SHAPES } Shape;
static const char *names[] = {"alu-join","loop","f64-join","partial","escape",
                             "undefined","mixed","outside-read","jit"};
enum { NV=64, NB=4, SAMPLES=9 };
typedef struct {
  AirFunction f;
  AirValue v[NV];
  AirBlock b[NB];
  int block_lines[NB];
  uint8_t abi[4];
} Builder;
typedef struct {
  AirMachineCode mc;
  AirE2kStats stats;
  uint32_t offsets[NB+1];
  unsigned rx;
#if NATIVE
  void *base, *entry;
  size_t allocation_size;
#endif
} Image;

static unsigned put(Builder *b,AirValue v) {
  unsigned i=b->f.nv++;
  CHECK(i<NV);
  v.line=100+(int)i;
  b->v[i]=v;
  return i;
}
static unsigned im(Builder *b,uint64_t n) {
  return put(b,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=n});
}
static unsigned arg(Builder *b,unsigned n) {
  return put(b,(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=n});
}
static unsigned addr(Builder *b,int off) {
  return put(b,(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)(int64_t)off});
}
static unsigned unary(Builder *b,AirOp op,AirType type,unsigned a) {
  return put(b,(AirValue){.op=op,.type=type,.a=a});
}
static unsigned bin(Builder *b,AirOp op,unsigned a,unsigned r) {
  return put(b,(AirValue){.op=op,.type=AIR_U64,.a=a,.b=r});
}
static unsigned load(Builder *b,int off,AirType type) {
  unsigned a=addr(b,off);
  return put(b,(AirValue){.op=AIR_LOAD,.type=type,.a=a,.aux=type==AIR_F64?40:8});
}
static void store(Builder *b,int off,unsigned v,int width) {
  unsigned a=addr(b,off);
  put(b,(AirValue){.op=AIR_STORE,.type=b->v[v].type,.a=a,.b=v,
                  .aux=width|(b->v[v].type==AIR_F64?32:0)});
}
static void block(Builder *b,AirExit exit,unsigned target,unsigned value) {
  unsigned k=b->f.nb++;
  CHECK(k<NB);
  b->f.block_lines=b->block_lines;
  b->block_lines[k]=(int)k+300;
  b->b[k]=(AirBlock){.start=k?b->b[k-1].end:0,.end=b->f.nv,
                     .result=value,.target=target,.exit=exit};
}

static void make(Builder *b,Shape shape,unsigned opt) {
  memset(b,0,sizeof *b);
  b->f=(AirFunction){.v=b->v,.block=b->b,.vcap=NV,.bcap=NB,.frame_size=24,
                    .is_aot=shape!=JIT,.e2k_ssa_flags=(uint8_t)opt,
                    .argc=3,.param_f64=b->abi};
  if (shape==LOOP) {
    store(b,-8,im(b,0),8);
    store(b,-16,im(b,0xdeadbeef),8); /* Definitely overwritten. */
    store(b,-16,arg(b,0),8);
    block(b,AIR_NEXT,0,0);
    unsigned i=load(b,-8,AIR_U64), limit=arg(b,1);
    unsigned cmp=put(b,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=i,.b=limit,.aux=AIR_CC_UGE});
    block(b,AIR_JNZ,3,cmp);
    i=load(b,-8,AIR_U64);
    unsigned sum=load(b,-16,AIR_U64);
    unsigned add=bin(b,AIR_MUL,bin(b,AIR_XOR,i,im(b,193)),im(b,31));
    store(b,-16,bin(b,AIR_ADD,sum,add),8);
    store(b,-8,bin(b,AIR_ADD,i,im(b,1)),8);
    block(b,AIR_JMP,1,0);
    i=load(b,-8,AIR_U64); sum=load(b,-16,AIR_U64);
    block(b,AIR_RET,0,bin(b,AIR_XOR,sum,i));
    return;
  }
  unsigned cond=arg(b,2);
  block(b,AIR_JNZ,2,cond);
  AirType type=shape==FP_JOIN?AIR_F64:AIR_U64;
  unsigned lhs=arg(b,0);
  if (type==AIR_F64) lhs=unary(b,AIR_BITCAST_I2F,type,lhs);
  else lhs=bin(b,AIR_ADD,lhs,im(b,17));
  store(b,-8,lhs,8);
  if (shape==PARTIAL) store(b,-4,im(b,0x10203040),4);
  block(b,AIR_JMP,3,0);
  unsigned rhs=arg(b,1);
  if (type==AIR_F64) rhs=unary(b,AIR_BITCAST_I2F,type,rhs);
  else rhs=bin(b,AIR_XOR,rhs,im(b,0xff55));
  if (shape!=UNDEF_JOIN) store(b,-8,rhs,8);
  block(b,AIR_NEXT,0,0);
  unsigned x=load(b,-8,shape==MIXED?AIR_I64:type);
  if (shape==FP_JOIN) x=unary(b,AIR_BITCAST_F2I,AIR_U64,x);
  if (shape==ESCAPE) x=addr(b,-8);
  if (shape==OUTSIDE_READ)
    x=put(b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=arg(b,0),.aux=8});
  block(b,AIR_RET,0,x);
}

static void build(Image *img,Shape shape,unsigned opt,unsigned rx,int audit) {
  Builder b;
  make(&b,shape,opt);
  AirCompileError detail={0};
  AirE2kBlockMap map={img->offsets,NB};
  img->rx=rx;
  img->offsets[NB]=0xcd0874ef;
  b.f.e2k_code_page_offset=(uint16_t)rx;
  b.f.e2k_stats=&img->stats;
  b.f.e2k_blocks=audit?&map:NULL;
  if (!air_compile_detailed(AIR_TARGET_E2K,&b.f,&img->mc,NULL,&detail)) {
    fprintf(stderr,"%s opt=%u: %s, line %u\n",names[shape],opt,detail.message,detail.line);
    exit(1);
  }
  CHECK(!detail.message && !detail.line && img->offsets[NB]==0xcd0874ef);
  if (!audit) return;
  CHECK(img->mc.size==img->stats.code_bytes);
  unsigned packets=0;
  for (size_t pc=0;pc<img->mc.size;) {
    uint64_t dec[AIR_E2K_DEC_WORDS];
    size_t n=air_e2k_decode(img->mc.bytes+pc,img->mc.size-pc,dec);
    CHECK(n && pc+n<=img->mc.size);
    CHECK(!(dec[AIR_E2K_DEC_FLAGS]&(AIR_E2K_D_CALL|AIR_E2K_D_RETURN|AIR_E2K_D_UNKNOWN)));
    if (dec[AIR_E2K_DEC_FLAGS]&(AIR_E2K_D_DISP|AIR_E2K_D_IBRANCH)) {
      int64_t to=(int64_t)pc+(int64_t)dec[AIR_E2K_DEC_DELTA];
      CHECK(to>=0 && (uint64_t)to<img->mc.size);
      unsigned page=(rx+(unsigned)to)&4095u;
      CHECK(page<0xdc0 || (page>=0xe00 && page<0xee0));
    }
    ++packets;
    pc+=n;
  }
  CHECK(packets==img->stats.packet_count);
}

#if NATIVE
static _Alignas(16) uint8_t guest_stack[1<<17];
static unsigned calls;
static void install(Image *i) {
  i->allocation_size=i->mc.size+i->rx;
  i->base=mmap(NULL,i->allocation_size,PROT_READ|PROT_WRITE|PROT_EXEC,
               MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  CHECK(i->base!=MAP_FAILED);
  i->entry=(uint8_t*)i->base+i->rx;
  memcpy(i->entry,i->mc.bytes,i->mc.size);
  __builtin___clear_cache(i->entry,(char*)i->entry+i->mc.size);
}
static void uninstall(Image *i) { CHECK(!munmap(i->base,i->allocation_size)); }
static uint64_t invoke_words(const Image *i,const uint64_t *in,unsigned argc) {
  AirE2kEntry e;
  int64_t bits[4];
  CHECK(argc<=4);
  memcpy(bits,in,argc*sizeof bits[0]);
  CHECK(air_e2k_entry_begin(&e,air_e2k_thread(),(uintptr_t)i->entry,
    (uintptr_t)(guest_stack+sizeof guest_stack),0,(uintptr_t)air_e2k_guest_leave,argc,bits));
  uint64_t r=(uint64_t)air_e2k_gateway(&e);
  CHECK(air_e2k_entry_end(&e)==AIR_E2K_ENTRY_DONE);
  return r;
}
static uint64_t invoke(const Image *i,const uint64_t in[3]) { return invoke_words(i,in,3); }
static uint64_t expected(Shape shape,const uint64_t in[3]) {
  if (shape==LOOP) {
    uint64_t sum=in[0];
    for (uint64_t i=0;i<in[1];++i) sum+=(i^193)*31;
    return sum^in[1];
  }
  if (shape==FP_JOIN) return in[in[2]!=0];
  if (in[2]) return in[1]^0xff55;
  uint64_t lhs=in[0]+17;
  if (shape==PARTIAL) lhs=(lhs&UINT32_MAX)|UINT64_C(0x1020304000000000);
  return lhs;
}
static void test(Image *i,Shape shape) {
  if (shape==ESCAPE || shape==UNDEF_JOIN || shape==OUTSIDE_READ) return;
  const uint64_t edge[]={0,UINT64_C(0x8000000000000000),UINT64_C(0x7ff849cc56789abc),
                         UINT64_C(0xfff0000000000000),UINT64_C(0x7ff0000000000001),
                         UINT64_MAX};
  install(i);
  for (unsigned j=0;j<128;++j) {
    uint64_t in[3]={shape==FP_JOIN?edge[j%6]:j*UINT64_C(0xa6c017d736ea3f), j, j&1};
    if (shape==FP_JOIN) in[1]=edge[(j+3)%6];
    CHECK(invoke(i,in)==expected(shape,in));
    ++calls;
  }
  uninstall(i);
}
static uint64_t ns(void) {
  struct timespec t;
  CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW,&t));
  return (uint64_t)t.tv_sec*UINT64_C(1000000000)+(uint64_t)t.tv_nsec;
}
static uint64_t ticks(void) {
  uint64_t n;
  __asm__ volatile ("rrd %%clkr, %0" : "=r"(n) :: "memory");
  return n;
}
static int by_u64(const void *x,const void *y) {
  uint64_t a=*(const uint64_t*)x,b=*(const uint64_t*)y;
  return (a>b)-(a<b);
}
static inline int u64_less(uint64_t a,uint64_t b) { return by_u64(&a, &b) < 0; }
AIR_DEFINE_SORT(u64_sort, uint64_t, u64_less)
static void measure(unsigned opt) {
  puts("ssa,shape,compile_ns,hot_ticks,bytes,packets,alsa,frame,gprs,spill_l,spill_s,"
       "frame_l,frame_s,homes,merge_live_ins");
  for (Shape shape=ALU_JOIN;shape<=FP_JOIN;++shape) {
    uint64_t compilation[SAMPLES], run[SAMPLES], in[3]={0x6543,64,1};
    Image img={0};
    build(&img,shape,opt,0,1);
    install(&img);
    for (unsigned j=0;j<SAMPLES;++j) {
      uint64_t begin=ns();
      for (unsigned n=0;n<128;++n) {
        Image fresh={0};
        build(&fresh,shape,opt,0,0);
        air_machine_code_dispose(&fresh.mc);
      }
      compilation[j]=(ns()-begin)/128;
      CHECK(invoke(&img,in)==expected(shape,in));
      begin=ticks();
      for (unsigned n=0;n<1024;++n) (void)invoke(&img,in);
      run[j]=ticks()-begin;
    }
    u64_sort(compilation,SAMPLES);
    u64_sort(run,SAMPLES);
    const AirE2kStats *s=&img.stats;
    printf("%u,%s,%"PRIu64",%.3f,%zu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
        opt,names[shape],compilation[SAMPLES/2],run[SAMPLES/2]/1024.0,
        img.mc.size,s->packet_count,s->alu_slots,s->frame_bytes,s->window_gprs,
        s->spills.loads,s->spills.stores,s->direct_frame.loads,s->direct_frame.stores,
        s->ssa_slots,s->ssa_merge_live_ins);
    uninstall(&img);
    air_machine_code_dispose(&img.mc);
  }
}
#endif

int main(int argc,char **argv) {
  if (argc!=1) {
#if NATIVE
    CHECK(argc==3 && !strcmp(argv[1],"--measure") &&
          (!strcmp(argv[2],"0") || !strcmp(argv[2],"1")));
    measure((unsigned)(argv[2][0]-'0'));
    return 0;
#else
    (void)argv; fprintf(stderr,"Timing is only supplied by physical e2k runs.\n");
    return 2;
#endif
  }
  unsigned builds=0;
  for (Shape shape=ALU_JOIN;shape<SHAPES;++shape) for (unsigned place=0;place<3;++place) {
    Image stock={0}, trial={0};
    unsigned rx=place==0?0:place==1?0xdb0:0xed8;
    build(&stock,shape,0,rx,1);
    build(&trial,shape,1,rx,1);
    CHECK(stock.stats.ssa_slots==0);
    if (shape<=FP_JOIN) {
      CHECK(trial.stats.ssa_slots==(shape==LOOP?2:1));
      CHECK(trial.stats.ssa_merge_live_ins && trial.stats.ssa_loads && trial.stats.ssa_stores);
      CHECK(trial.stats.frame_bytes==0 && trial.stats.memory.loads==0 && trial.stats.memory.stores==0);
      if (shape==LOOP) CHECK(trial.stats.ssa_dead_stores>=1);
    } else {
      CHECK(!trial.stats.ssa_slots && stock.mc.size==trial.mc.size);
      CHECK(!memcmp(stock.mc.bytes,trial.mc.bytes,stock.mc.size));
      CHECK(!memcmp(stock.offsets,trial.offsets,sizeof stock.offsets));
    }
#if NATIVE
    test(&stock,shape);
    test(&trial,shape);
#endif
    if (!place)
      printf("%s bytes %zu -> %zu, packets %u -> %u, frame %u -> %u, "
             "frame accesses %u/%u -> %u/%u, spill %u/%u -> %u/%u\n",names[shape],
             stock.mc.size,trial.mc.size,stock.stats.packet_count,trial.stats.packet_count,
             stock.stats.frame_bytes,trial.stats.frame_bytes,
             stock.stats.direct_frame.loads,stock.stats.direct_frame.stores,
             trial.stats.direct_frame.loads,trial.stats.direct_frame.stores,
             stock.stats.spills.loads,stock.stats.spills.stores,
             trial.stats.spills.loads,trial.stats.spills.stores);
    builds+=2;
    air_machine_code_dispose(&stock.mc);
    air_machine_code_dispose(&trial.mc);
  }
  printf("e2k AOT frame SSA: %u exact images",builds);
#if NATIVE
  printf(", %u guest/reference calls",calls);
#endif
  puts(" passed");
  return 0;
}
