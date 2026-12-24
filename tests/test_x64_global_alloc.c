#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include "air/x64_layout.h"
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>

/* String-based public IR -> internals for allocation evidence, then a fresh
 * public compile for native execution; the oracle never uses the allocator. */
static double cb(void) {return 6.25;}
static void split(void) {
  const char *src="air 3\nfn f f64 f64 u64\ncall 0 0 1 0 0 0 0 -1 0 0\n"
    "block 0\n0 = arg f64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = fadd f64 0 0 0 0 0\n3 = call f64 1 0 0 0 0\n"
    "4 = fadd f64 2 3 0 0 0\nret 4\n";
  AirTextProgram *p=air_text_parse(src,strlen(src),NULL); assert(p);
  AirFunction *f=air_text_function(p); f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0}; X64Layout l={0};
  assert(air_valid(f) && air_optimize(f,&a) && x64_allocate(f,&a,&l));
  assert(a.seg_off && a.seg_off[3]-a.seg_off[2]==2 && a.nmoves>0);
  int before,after,bs,as;
  assert(air_home_at(&a,2,3,&before,&bs) && before==-1 && bs>=0);
  assert(air_home_at(&a,2,4,&after,&as) && after>=0);
  free(l.arg_is_reg); free(l.arg_loc); free(a.last); free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot); air_allocation_segments_dispose(&a); air_text_free(p);
  p=air_text_parse(src,strlen(src),NULL);assert(p); f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0}; assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  double(*fn)(double,uintptr_t)=mem;
  for(int i=-256;i<=256;i++) { double x=i*.25+.125;assert(fn(x,(uintptr_t)cb)==2*x+6.25); }
  printf("513 float callback cases; spill to XMM transition, %zu code bytes\n",m.size);
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}

/* The branch arms are mutually exclusive. Defining v2 before a final
 * use of v1 makes them interfere even if the v2 write is itself unused. */
static void holes(int overlap) {
  AirVar vars[3]={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64}, {.op=AIR_IMM,.type=AIR_U64,.imm=4},
    {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=0}, {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},{.op=AIR_VSET,.type=AIR_U64,.a=4,.imm=1},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1}, {.op=AIR_VSET,.type=AIR_U64,.a=6,.imm=2},
    {.op=AIR_VGET,.type=AIR_U64,.imm=overlap?1:2},
  };
  AirBlock b[]={{.end=1,.exit=AIR_JNZ,.result=0,.target=2},
      {.start=1,.end=4,.exit=AIR_RET,.result=3},{.start=4,.end=9,.exit=AIR_RET,.result=8}};
  uint8_t abi=0; AirFunction f={.v=v,.nv=9,.block=b,.nb=3,.vars=vars,.nvars=3,.argc=1,.param_f64=&abi};
  int homes[]={3,-1,-1},slots[]={-1,0,1};
  AirAllocation a={.var_reg=homes,.var_slot=slots,.saved_gprs=1<<3,.var_slots=2};
  assert(air_valid(&f)); assert(x64_share_var_holes(&f,&a)==(overlap?1u:2u));
  assert(homes[0]==3 && homes[1]==3 && homes[2]==(overlap?-1:3));
  assert(a.var_slots==(overlap?1u:0u));
}

/* Only a unique join read can bypass its stable variable home. */
static void join_move(int extra_read) {
  char src[1600];snprintf(src,sizeof(src),
    "air 3\nfn f u64 u64 u64\nslot u64\nslot u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = vset u64 0 0 0 0 0\njnz 1 2\nblock 1\n"
    "3 = vget u64 0 0 0 0 0\n4 = imm u64 0 0 0 0 7\n"
    "5 = mul u64 3 4 0 0 0\n6 = imm u64 0 0 0 0 3\n"
    "7 = add u64 5 6 0 0 0\n8 = vset u64 7 0 0 0 1\njmp 3\nblock 2\n"
    "9 = vget u64 0 0 0 0 0\n10 = imm u64 0 0 0 0 5\n"
    "11 = xor u64 9 10 0 0 0\n12 = imm u64 0 0 0 0 9\n"
    "13 = add u64 11 12 0 0 0\n14 = vset u64 13 0 0 0 1\nnext\nblock 3\n"
    "15 = vget u64 0 0 0 0 1\n%s",extra_read?
    "16 = vget u64 0 0 0 0 1\n17 = add u64 15 16 0 0 0\nret 17\n":"ret 15\n");
  AirTextProgram *p=air_text_parse(src,strlen(src),NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(f) && air_optimize(f,&a) && x64_allocate(f,&a,&l));
  assert(l.phi_moves==(extra_read?0u:2u));
  free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,strlen(src),NULL);assert(p);f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(uint64_t,uint64_t)=mem;
  for(uint64_t i=0;i<513;i++) for(unsigned b=0;b<2;b++) {
    uint64_t x=i*UINT64_C(0x9e3779b97f4a7c15),y=b?(x^5)+9:x*7+3;
    assert(fn(x,b)==(extra_read?y+y:y));
  }
  printf("%u planned incoming transfers, join (%s), 1026 native cases, %zu bytes\n",
    l.phi_moves,extra_read?"repeated read":"unique read",m.size);
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}
/* Signed/unsigned extension and complement use explicit scalar operands,
 * not implicit ABI scratch registers. Check that they actually get a
 * global assignment before checking the independently calculated answers. */
static void scalar_extensions(void) {
  const char *src="air 3\nfn f u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = sext u64 0 0 0 1 0\n2 = zext u64 0 0 0 2 0\n"
    "3 = bnot u64 1 0 0 0 0\n4 = neg u64 2 0 0 0 0\n5 = xor u64 3 4 0 0 0\nret 5\n";
  AirTextProgram *p=air_text_parse(src,strlen(src),NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l)&&a.seg_count);
  free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,strlen(src),NULL);assert(p);f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(uint64_t)=mem;
  for(unsigned i=0;i<65536;i++) {
    uint64_t x=UINT64_C(0x5bad0000)|i;
    uint64_t sext=(x&127) - (x&128);
    assert(fn(x)==(~sext ^ (UINT64_C(0)-(x&65535))));
  }
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}
/* Both operands of the emitter's forward/backward byte copy must remain
 * available. Exercise ordinary overlapping, disjoint, and self copies. */
static void small_copy(void) {
  const char *src="air 3\nfn f u64 u64 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n2 = arg u64 0 0 0 0 2\n"
    "3 = memcpy_small u64 0 1 0 0 31\nret 2\n";
  AirTextProgram *p=air_text_parse(src,strlen(src),NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l)&&a.seg_count);
  free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,strlen(src),NULL);assert(p);f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(void*,void*,uint64_t)=mem;
  for(unsigned dst=0;dst<48;dst++)for(unsigned from=0;from<48;from++) {
    unsigned char have[80],want[80];
    for(unsigned j=0;j<sizeof have;j++)have[j]=want[j]=(unsigned char)(13*j+dst);
    memmove(want+dst,want+from,31);uint64_t q=dst+51u*from;
    assert(fn(have+dst,have+from,q)==q && !memcmp(have,want,sizeof have));
  }
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}

/* The selected blocks and classic tail communicate only through a stable
 * AirVar, never by carrying a raw temporary over the region boundary. */
static void mixed_dispatch_regions(void) {
  enum { N=264 }; char *src=calloc(1,65536);assert(src);size_t pos=0;
#define APP(...) do {int n=snprintf(src+pos,65536-pos,__VA_ARGS__);assert(n>=0 && (size_t)n<65536-pos);pos+=(size_t)n;}while(0)
  APP("air 3\nfn f u64 u64\nslot u64\nblock 0\n0 = arg u64 0 0 0 0 0\n1 = vset u64 0 0 0 0 0\nnext\n");
  unsigned id=2;
  for(unsigned k=1;k<=N;k++,id+=4)
    APP("block %u\n%u = vget u64 0 0 0 0 0\n%u = imm u64 0 0 0 0 %u\n%u = add u64 %u %u 0 0 0\n%u = vset u64 %u 0 0 0 0\nnext\n",
        k,id,id+1,k,id+2,id,id+1,id+3,id+2);
  APP("block %u\n%u = vget u64 0 0 0 0 0\nret %u\n",N+1,id,id);
#undef APP
  AirTextProgram *p=air_text_parse(src,pos,NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l));
  assert(a.seg_off && a.seg_off[6]>a.seg_off[2] && a.seg_off[id+1]==a.seg_off[id]);
  free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,pos,NULL);assert(p);f=air_text_function(p);free(src);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(uint64_t)=mem;
  for(unsigned i=0;i<257;i++) {uint64_t x=i*UINT64_C(0x9e3779b97f4a7c15);assert(fn(x)==x+N*(N+1)/2);}
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}
/* More simultaneously live integer values than there are registers. A later,
 * shorter-lived value can only be placed by evicting a longer-lived piece to
 * memory; all the evicted value's reads then come from its spill home. Run
 * the result so a wrong home is a value mismatch, not just an allocation
 * shape. */
static void pressure_eviction(void) {
  enum { NLONG = 16 };
  char src[4096]; size_t pos = 0;
#define APP(...) do {int n=snprintf(src+pos,sizeof src-pos,__VA_ARGS__); \
    assert(n>=0 && (size_t)n<sizeof src-pos);pos+=(size_t)n;}while(0)
  APP("air 3\nfn f u64 u64\nblock 0\n0 = arg u64 0 0 0 0 0\n");
  unsigned id = 1, longv[NLONG];
  for (unsigned k = 0; k < NLONG; k++, id += 2) {
    APP("%u = imm u64 0 0 0 0 %u\n", id, k + 1);
    APP("%u = add u64 0 %u 0 0 0\n", id + 1, id);
    longv[k] = id + 1;
  }
  unsigned shortv = id++;
  APP("%u = mul u64 %u %u 0 0 0\n", shortv, longv[0], longv[1]);
  unsigned acc = shortv;
  for (unsigned k = 0; k < NLONG; k++) {
    APP("%u = add u64 %u %u 0 0 0\n", id, acc, longv[k]);
    acc = id++;
  }
  APP("ret %u\n", acc);
#undef APP
  AirTextProgram *p=air_text_parse(src,pos,NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l)&&a.seg_off);
  unsigned spilled=0;
  for(unsigned v=0;v<f->nv;v++) if(a.spill[v]>=0) spilled++;
  assert(spilled); /* pressure genuinely forced memory homes */
  free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,pos,NULL);assert(p);f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(uint64_t)=mem;
  for(unsigned x=0;x<512;x++) {
    uint64_t expect=(uint64_t)(x+1)*(x+2)+(uint64_t)NLONG*x+NLONG*(NLONG+1)/2;
    assert(fn(x)==expect);
  }
  printf("%u longs, eviction forced %u spilled values, 512 native cases, %zu bytes\n",
         NLONG, spilled, m.size);
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}
int main(void){small_copy();mixed_dispatch_regions();scalar_extensions();join_move(0);join_move(1);holes(0);holes(1);split();pressure_eviction();puts("CFG disjoint-arm sharing and live-slot collision control passed");}
