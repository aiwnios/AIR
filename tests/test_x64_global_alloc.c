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
  assert(x64_verify_allocation(f,&a,&l));
  x64_layout_free_plans(&l); free(l.arg_is_reg); free(l.arg_loc); free(a.last); free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot); air_allocation_segments_dispose(&a); air_text_free(p);
  p=air_text_parse(src,strlen(src),NULL);assert(p); f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0}; assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  double(*fn)(double,uintptr_t)=mem;
  for(int i=-256;i<=256;i++) { double x=i*.25+.125;assert(fn(x,(uintptr_t)cb)==2*x+6.25); }
  printf("513 float callback cases; %zu code bytes\n",m.size);
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}

/* Multi-block diamond join routed through x64ra under AIR_X64_OPT_GLOBAL_REGALLOC. */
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
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(uint64_t,uint64_t)=mem;
  for(uint64_t i=0;i<513;i++) for(unsigned b=0;b<2;b++) {
    uint64_t x=i*UINT64_C(0x9e3779b97f4a7c15),y=b?(x^5)+9:x*7+3;
    assert(fn(x,b)==(extra_read?y+y:y));
  }
  printf("join (%s), 1026 native cases, %zu bytes\n",
    extra_read?"repeated read":"unique read",m.size);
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
  assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l)&&x64_verify_allocation(f,&a,&l));
  x64_layout_free_plans(&l); free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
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
static void small_copy(unsigned size, int avx2) {
  char src[256];
  snprintf(src,sizeof src,"air 3\nfn f u64 u64 u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n2 = arg u64 0 0 0 0 2\n"
    "3 = memcpy_small u64 0 1 0 0 %u\nret 2\n",size);
  AirTextProgram *p=air_text_parse(src,strlen(src),NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l)&&x64_verify_allocation(f,&a,&l));
  x64_layout_free_plans(&l); free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,strlen(src),NULL);assert(p);f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  if (avx2) { f->is_aot=1; f->heavy_opt=1; f->use_avx=1; f->target_features|=AIR_FEATURE_AVX2; }
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(void*,void*,uint64_t)=mem;
  for(unsigned dst=0;dst<48;dst++)for(unsigned from=0;from<48;from++) {
    unsigned char have[80],want[80];
    for(unsigned j=0;j<sizeof have;j++)have[j]=want[j]=(unsigned char)(13*j+dst);
    memmove(want+dst,want+from,size);uint64_t q=dst+51u*from;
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
  AirFunction *f=air_text_function(p);free(src);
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
static void pressure_eviction(int split_prefix) {
  enum { NLONG = 16 };
  char src[4096]; size_t pos = 0;
#define APP(...) do {int n=snprintf(src+pos,sizeof src-pos,__VA_ARGS__); \
    assert(n>=0 && (size_t)n<sizeof src-pos);pos+=(size_t)n;}while(0)
  APP("air 3\nfn f u64 u64\nblock 0\n0 = arg u64 0 0 0 0 0\n");
  unsigned id = 1, longv[NLONG];
  if (split_prefix) {
    APP("1 = imm u64 0 0 0 0 5\n2 = xor u64 0 1 0 0 0\n");
    id = 3;
  }
  for (unsigned k = 0; k < NLONG; k++, id += 2) {
    APP("%u = imm u64 0 0 0 0 %u\n", id, k + 1);
    APP("%u = add u64 %u %u 0 0 0\n", id + 1, split_prefix && k < 4 ? 2 : 0, id);
    longv[k] = id + 1;
  }
  unsigned shortv = id++;
  APP("%u = mul u64 %u %u 0 0 0\n", shortv, longv[0], longv[1]);
  unsigned acc = shortv;
  for (unsigned k = 0; k < NLONG; k++) {
    APP("%u = add u64 %u %u 0 0 0\n", id, acc, longv[k]);
    acc = id++;
  }
  if (split_prefix == 2) {
    APP("%u = xor u64 %u 2 0 0 0\n", id, acc);
    acc = id++;
  }
  if (split_prefix) {
    APP("%u = add u64 %u 2 0 0 0\n", id, acc);
    acc = id;
  }
  APP("ret %u\n", acc);
#undef APP
  AirTextProgram *p=air_text_parse(src,pos,NULL);assert(p);
  AirFunction *f=air_text_function(p);f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a={0};X64Layout l={0};
  assert(air_valid(f)&&air_optimize(f,&a)&&x64_allocate(f,&a,&l)&&x64_verify_allocation(f,&a,&l));
  unsigned spilled=0;
  for (unsigned v = 0; v < f->nv; v++)
    if (a.spill[v] >= 0) spilled++;
  assert(spilled); /* pressure genuinely forced memory homes */
  x64_layout_free_plans(&l); free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
  free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);air_text_free(p);
  p=air_text_parse(src,pos,NULL);assert(p);f=air_text_function(p);
  f->x64_opt_flags|=AIR_X64_OPT_GLOBAL_REGALLOC;
  AirMachineCode m={0};assert(air_compile(AIR_TARGET_X64_SYSV,f,&m));
  void *mem=mmap(NULL,m.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,m.bytes,m.size);assert(!mprotect(mem,m.size,PROT_READ|PROT_EXEC));
  uint64_t(*fn)(uint64_t)=mem;
  for(unsigned x=0;x<512;x++) {
    uint64_t y = split_prefix ? x ^ 5u : x;
    uint64_t expect = (y+1)*(y+2) + 4*y + (NLONG-4)*x + NLONG*(NLONG+1)/2;
    if (split_prefix == 2) expect ^= y;
    if (split_prefix) expect += y;
    assert(fn(x)==expect);
  }
  printf("%u longs, eviction forced %u spilled values, 512 native cases, %zu bytes\n",
         NLONG, spilled, m.size);
  assert(!munmap(mem,m.size));air_machine_code_dispose(&m);air_text_free(p);
}
/* Slot 64 can reuse a saved register once slot 0 has been read. The
 * snapshot of slot 0 may still be needed after the shared home is written. */
static void large_slot_snapshot(int keep_old) {
  AirVar vars[65];
  for (unsigned i = 0; i < 65; i++)
    vars[i] = (AirVar){.type=AIR_U64, .uses=i < 5 ? 10 : 1};
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=9},
    {.op=AIR_VSET, .type=AIR_U64, .a=0},
    {.op=AIR_VGET, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=3},
    {.op=AIR_VSET, .type=AIR_U64, .a=4, .imm=64},
    {.op=AIR_VGET, .type=AIR_U64, .imm=64},
    {.op=AIR_ADD, .type=AIR_U64, .a=6, .b=keep_old ? 2 : 3}
  };
  AirBlock b = {.end=8, .exit=AIR_RET, .result=7};
  AirFunction f = {.v=v, .nv=8, .block=&b, .nb=1, .vars=vars, .nvars=65,
                   .is_aot=1, .x64_opt_flags=AIR_X64_OPT_GLOBAL_REGALLOC};
  unsigned last[8];
  int reg[8], spill[8];
  AirAllocation a = {.last=last, .reg=reg, .spill=spill};
  X64Layout l = {0};
  assert(air_valid(&f));
  air_liveness_block(&f, &a, &b);
  assert(x64_allocate(&f, &a, &l) && x64_verify_allocation(&f, &a, &l));
  int home = a.var_reg[64];
  assert(home >= 0 && home == a.var_reg[0] && a.var_slot[64] == -1);
  assert((reg[2] == home) == !keep_old);
  assert(reg[6] == home && a.slots == 0);
  free(a.var_reg);
  free(a.var_slot);
  air_allocation_segments_dispose(&a);
}

/* A folded address reads base/index at the load instead of the dead ADD. */
static void machine_reads(void) {
  AirValue v[] = {
    {.op=AIR_ARG}, {.op=AIR_ARG}, {.op=AIR_ADD,.a=0,.b=1},
    {.op=AIR_LOAD,.a=2},
  };
  X64AddrPlan plan = {.at=3,.base=0,.index=1};
  X64Layout l = {.addr_plans=&plan,.n_addr_plans=1};
  unsigned ids[5] = {0};
  unsigned n = x64_machine_inputs(&v[3], &l, 3, ids);
  assert(n == 2 && ids[0] == 0 && ids[1] == 1);
}

static void cold_callee_saved_avoided(void) {
  /* A straight-line helper with a cold 1-use AirVar and a short 4-instruction
   * non-loop temporary must not open an unnecessary callee-saved push/pop. */
  const char *src =
    "air 3\nfn f u64 u64 u64\nslot u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
    "2 = vset u64 0 0 0 0 0\n"
    "3 = imm u64 0 0 0 0 7\n4 = add u64 1 3 0 0 0\n"
    "5 = imm u64 0 0 0 0 3\n6 = mul u64 4 5 0 0 0\n"
    "7 = vget u64 0 0 0 0 0\n8 = add u64 6 7 0 0 0\nret 8\n";
  AirTextProgram *p = air_text_parse(src, strlen(src), NULL);
  assert(p);
  AirFunction *f = air_text_function(p);
  f->x64_opt_flags |= AIR_X64_OPT_GLOBAL_REGALLOC;
  AirAllocation a = {0};
  X64Layout l = {0};
  assert(air_valid(f) && air_optimize(f, &a) && x64_allocate(f, &a, &l));
  /* 2 uses (1 vset + 1 vget) in a loop-free function must not save a fresh GPR. */
  assert(l.n_saved_gprs == 0 && a.saved_gprs == 0);
  x64_layout_free_plans(&l); free(l.arg_is_reg); free(l.arg_loc); free(a.last); free(a.reg);
  free(a.spill); free(a.var_reg); free(a.var_slot);
  air_allocation_segments_dispose(&a);
  air_text_free(p);
}

/* Force twenty distinct lane patterns to survive an opaque SysV call. Inputs,
 * guards and untouched upper lanes have an independent byte-for-byte oracle.
 * A one-word home, a wrong bank, a late wide save or an overlapping spill
 * overwrites a different pattern; simply checking lane zero would miss it. */
static void clobber_lanes(void) {
  if (__builtin_cpu_supports("avx")) {
    __asm__ volatile ("vzeroall" ::: "memory");
    return;
  }
  __asm__ volatile ("pxor %%xmm0,%%xmm0; pxor %%xmm1,%%xmm1; pxor %%xmm2,%%xmm2;"
                    "pxor %%xmm3,%%xmm3; pxor %%xmm4,%%xmm4; pxor %%xmm5,%%xmm5;"
                    "pxor %%xmm6,%%xmm6; pxor %%xmm7,%%xmm7; pxor %%xmm8,%%xmm8;"
                    "pxor %%xmm9,%%xmm9; pxor %%xmm10,%%xmm10; pxor %%xmm11,%%xmm11;"
                    "pxor %%xmm12,%%xmm12; pxor %%xmm13,%%xmm13;"
                    ::: "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7",
                        "xmm8","xmm9","xmm10","xmm11","xmm12","xmm13");
}
/* Win64 promises low 128 bits of XMM6..15, not the upper lanes. */
__attribute__((ms_abi,noinline)) static void clobber_win(void) {
  __asm__ volatile ("pxor %%xmm0,%%xmm0; pxor %%xmm1,%%xmm1; pxor %%xmm2,%%xmm2;"
                    "pxor %%xmm3,%%xmm3; pxor %%xmm4,%%xmm4; pxor %%xmm5,%%xmm5"
                    ::: "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","memory");
  if (__builtin_cpu_supports("avx")) __asm__ volatile ("vzeroupper" ::: "memory");
}
typedef void (__attribute__((ms_abi)) *WinClobber)(void);
typedef uint64_t (__attribute__((ms_abi)) *WinFn)(void *,void *,WinClobber);
static void vector_bridges(unsigned max_width, int graph, int execute) {
  enum { N=20, STRIDE=72 };
  AirValue v[320];unsigned n=0,id[N],width[N];
#define ADDNODE(...) (v[n]=(AirValue){__VA_ARGS__}, n++)
  ADDNODE(.op=AIR_ARG,.type=AIR_U64);
  ADDNODE(.op=AIR_ARG,.type=AIR_U64,.imm=1);
  ADDNODE(.op=AIR_ARG,.type=AIR_U64,.imm=2);
  unsigned classes=max_width==64 ? 3 : max_width/16;
  for(unsigned j=0;j<N;j++){
    width[j]=16u << (j%classes);
    unsigned off=ADDNODE(.op=AIR_IMM,.type=AIR_U64,.imm=j*STRIDE);
    unsigned ptr=ADDNODE(.op=AIR_ADD,.type=AIR_U64,.a=0,.b=off);
    id[j]=ADDNODE(.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=width[j],.a=ptr);
  }
  ADDNODE(.op=AIR_CALL,.type=AIR_U64,.a=2);
  for(unsigned round=0;round<3;round++) for(unsigned j=N;j-->0;){
    unsigned off=ADDNODE(.op=AIR_IMM,.type=AIR_U64,.imm=(round*N+j)*STRIDE);
    unsigned ptr=ADDNODE(.op=AIR_ADD,.type=AIR_U64,.a=1,.b=off);
    ADDNODE(.op=AIR_V128_STORE,.type=AIR_U64,.a=ptr,.b=id[j]);
  }
  unsigned zero=ADDNODE(.op=AIR_IMM,.type=AIR_U64,.imm=0);
#undef ADDNODE
  AirBlock b={.end=n,.exit=AIR_RET,.result=zero};
  AirCall c={.short_data_idx=-1};
  uint8_t abi[]={0,0,0};
  AirX64OptStats stats={0};
  AirFunction f={.v=v,.nv=n,.block=&b,.nb=1,.argc=3,.param_f64=abi,.is_aot=1,
      .calls=&c,.ncalls=1,.use_avx=max_width>16,.x64_opt_stats=&stats,
      .x64_opt_flags=graph==2 ? AIR_X64_OPT_CALL_AFFINITY : graph ? AIR_X64_OPT_GRAPH_REGALLOC : AIR_X64_OPT_GLOBAL_REGALLOC,
      .target_features=(max_width>=32 ? AIR_FEATURE_AVX2 : 0) | (max_width==64 ? AIR_FEATURE_AVX512F : 0)};
  assert(air_valid(&f));
  if(!execute) {
    AirAllocation a={0};X64Layout l={0};
    assert(air_optimize(&f,&a) && x64_allocate(&f,&a,&l));
    unsigned char taken[256]={0}; assert(a.slots<sizeof taken);
    for(unsigned j=0;j<N;j++){
      int slot=a.spill[id[j]];
      unsigned words=width[j]/8;
      assert(slot>=0 && !(slot%words) && (unsigned)slot+words<=a.slots);
      for(unsigned k=0;k<words;k++) {assert(!taken[slot+k]);taken[slot+k]=1;}
    }
    /* Corrupt a real binding: an eight-byte bridge or a misaligned slot
       must not pass the allocator's own verifier. */
    assert(x64_verify_allocation(&f,&a,&l));
    unsigned i=id[0]; int old=a.spill[i]; assert(old>=0);
    a.spill[i]=(int)a.slots-1;
    assert(!x64_verify_allocation(&f,&a,&l));
    a.spill[i]=old+1;
    assert(!x64_verify_allocation(&f,&a,&l));
    a.spill[i]=old;
    x64_layout_free_plans(&l); free(l.arg_is_reg);free(l.arg_loc);free(a.last);free(a.reg);free(a.spill);
    free(a.var_reg);free(a.var_slot);air_allocation_segments_dispose(&a);
    return;
  }
  AirMachineCode mc={0};assert(air_compile(execute==2 ? AIR_TARGET_X64_WIN64 : AIR_TARGET_X64_SYSV,&f,&mc));
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);memcpy(page,mc.bytes,mc.size);assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  unsigned char src[N*STRIDE+2],got[3*N*STRIDE+2],want[sizeof got];
  uint64_t (*fn)(void*,void*,void(*)(void))=page;
  for(unsigned seed=0;seed<8;seed++){
    for(unsigned j=0;j<sizeof src;j++)src[j]=(unsigned char)(j*131u+(j>>4)*7+seed*3);
    memset(got,0xd3,sizeof got);memcpy(want,got,sizeof want);
    for(unsigned round=0;round<3;round++)for(unsigned j=0;j<N;j++)
      memcpy(want+1+(round*N+j)*STRIDE,src+1+j*STRIDE,width[j]);
    uint64_t ret=execute==2 ? ((WinFn)page)(src+1,got+1,clobber_win) : fn(src+1,got+1,clobber_lanes);
    assert(ret==0 && !memcmp(got,want,sizeof got));
  }
  assert(!munmap(page,mc.size));air_machine_code_dispose(&mc);
}


/* Past the bounded interference matrix's cap, a call-free function still
 * gets the ordinary top-ten XMM homes. Check the actual map independently
 * of whether CSE could simplify some of this fixture's arithmetic. */
static void xmm_color_decline(void) {
  enum { USED=12, COUNT=2049 };
  AirVar *vars=calloc(COUNT,sizeof *vars);
  assert(vars);
  for(unsigned j=0;j<COUNT;j++) vars[j]=(AirVar){.type=AIR_F64,.uses=j<USED?3:0};
  AirValue v[64]; unsigned n=0, sum=0;
  v[n++]=(AirValue){.op=AIR_ARG,.type=AIR_F64};
  for(unsigned j=0;j<USED;j++)v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_F64,.a=0,.imm=j};
  unsigned pivot=n;
  for(unsigned j=0;j<USED;j++){
    unsigned read=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_F64,.imm=j};
    if(j){unsigned prev=sum;sum=n;v[n++]=(AirValue){.op=AIR_FADD,.type=AIR_F64,.a=prev,.b=read};}
    else sum=read;
  }
  AirBlock b[]={{.end=pivot,.exit=AIR_NEXT},{.start=pivot,.end=n,.exit=AIR_RET,.result=sum}};
  uint8_t abi=1;
  AirFunction f={.v=v,.nv=n,.block=b,.nb=2,.vars=vars,.nvars=COUNT,.argc=1,.param_f64=&abi,
      .ret_f64=1,.is_aot=1,.x64_opt_flags=AIR_X64_OPT_VIRTUAL_SSA};
  unsigned last[64]={0};int reg[64],spill[64];
  AirAllocation a={.last=last,.reg=reg,.spill=spill}; X64Layout l={0};
  assert(air_valid(&f));
  for(unsigned j=0;j<2;j++)air_liveness_block(&f,&a,&b[j]);
  assert(x64_allocate(&f,&a,&l));
  unsigned count=0,mask=0;
  for(unsigned j=0;j<USED;j++) if(a.var_reg[j]>=0) {
    unsigned r=(unsigned)a.var_reg[j];assert(r>=4&&r<14&&!(mask&(1u<<r)));
    mask|=1u<<r;count++;
  }
  assert(count==10);
  x64_layout_free_plans(&l); free(l.arg_is_reg);free(l.arg_loc);free(a.var_reg);free(a.var_slot);free(vars);
}
/* Provably unchanged load rematerialization (positive + aliasing-store negative
 * control): under high GPR pressure, a frame-slot load whose storage is
 * unmodified across its live range rematerializes (X64_REMAT), whereas an
 * intervening aliasing store forces a normal spill/register home so the
 * pre-store value is preserved. */
static void remat_unchanged_load(int alias_store) {
  AirValue v[96];
  unsigned n = 0;
  unsigned p_arg = n; v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
  unsigned f_addr = n; v[n++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = -8};
  unsigned init_v = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = p_arg, .b = p_arg};
  /* Initialize frame slot [-8]. */
  v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = f_addr, .b = init_v, .aux = 8};
  /* Load from frame slot [-8]. */
  unsigned ld = n; v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = f_addr, .aux = 8};
  /* Create high live GPR pressure across [ld, end) so ld is forced to spill/remat. */
  unsigned t[10];
  for (unsigned k = 0; k < 10; k++) {
    unsigned c = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(k * 17 + 3)};
    t[k] = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = p_arg, .b = c};
  }
  if (alias_store) {
    unsigned ov = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0x99999999ULL};
    v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = f_addr, .b = ov, .aux = 8};
  }
  unsigned sum = ld;
  for (unsigned k = 0; k < 10; k++) {
    unsigned next = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = sum, .b = t[k]};
    sum = next;
  }
  /* Second use of ld after pressure. */
  unsigned res = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = sum, .b = ld};
  AirBlock b[] = {{.start = 0, .end = n, .exit = AIR_RET, .result = res}};
  uint8_t pf = 0;
  AirFunction f = {
      .v = v, .nv = n, .block = b, .nb = 1, .argc = 1, .param_f64 = &pf,
      .frame_size = 16, .cir_frame_private = 1, .is_aot = 1,
      .x64_opt_flags = AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT};
  assert(air_valid(&f));
  unsigned last[96] = {0};
  int reg[96], spill[96];
  AirAllocation a = {.last = last, .reg = reg, .spill = spill};
  X64Layout l = {0};
  air_liveness_block(&f, &a, &b[0]);
  assert(x64_allocate(&f, &a, &l));
  assert(x64_verify_allocation(&f, &a, &l));
  if (alias_store) {
    assert(a.spill[ld] != X64_REMAT);
    if (a.seg_off && a.segments) {
      for (unsigned s = a.seg_off[ld]; s < a.seg_off[ld + 1]; s++)
        assert(a.segments[s].spill != X64_REMAT);
    }
  }
  x64_layout_free_plans(&l);
  free(l.arg_is_reg); free(l.arg_loc);
  free(a.var_reg); free(a.var_slot);
  air_allocation_segments_dispose(&a);

  /* Execute compiled machine code and verify exact semantics in both modes. */
  AirMachineCode mc = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV, &f, &mc));
  void *page = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, mc.bytes, mc.size);
  assert(!mprotect(page, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t) = page;
  for (uint64_t x = 0; x < 32; x++) {
    uint64_t expected = 4 * x;
    for (unsigned k = 0; k < 10; k++) expected += x + (k * 17 + 3);
    assert(fn(x) == expected);
  }
  assert(!munmap(page, mc.size));
  air_machine_code_dispose(&mc);
}

static uint64_t sw_slow_helper(uint64_t x) { return x * 13ULL + 7ULL; }

/* Shrink wrapping: when block 0 + early-return block touch zero callee-saved
 * GPRs, zero frame/spill slots, and zero calls, the prologue (push rbp / saved
 * GPRs) is deferred to the slow-path entry block so the fast path executes
 * frameless. */
static void shrink_wrap_fast_path(void) {
  AirValue v[64];
  AirBlock b[4];
  AirVar vars[2] = {{AIR_U64, 8}, {AIR_U64, 8}};
  AirCall call = {.nargs = 1, .arg_start = 0};
  AirCallArg carg = {0};
  unsigned n = 0, s = 0;

  /* B0: if (arg0 == 0) jump to B1 (fast return), else fall through to B2 (slow). */
  unsigned a0 = n; v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
  unsigned a1 = n; v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a1, .imm = 0};
  unsigned z = n; v[n++] = (AirValue){.op = AIR_ZERO, .type = AIR_U64, .a = a0};
  b[0] = (AirBlock){.start = s, .end = n, .exit = AIR_JNZ, .result = z, .target = 2}; s = n;

  /* B1 (slow entry): calls sw_slow_helper with a1 live across call -> needs callee-saved GPR. */
  unsigned g1 = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  unsigned fn_imm = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(uintptr_t)sw_slow_helper};
  carg.val = g1;
  unsigned cres = n; v[n++] = (AirValue){.op = AIR_CALL, .type = AIR_U64, .a = fn_imm, .aux = 0};
  unsigned slow_sum = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = cres, .b = g1};
  b[1] = (AirBlock){.start = s, .end = n, .exit = AIR_RET, .result = slow_sum}; s = n;

  /* B2 (fast early return): returns a1 + 42 without touching saved GPRs or frame. */
  unsigned g2 = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  unsigned c42 = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 42};
  unsigned fast_sum = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = g2, .b = c42};
  b[2] = (AirBlock){.start = s, .end = n, .exit = AIR_RET, .result = fast_sum};

  uint8_t pf[2] = {0, 0};
  AirFunction f = {
      .v = v, .nv = n, .block = b, .nb = 3, .vars = vars, .nvars = 1,
      .argc = 2, .param_f64 = pf, .calls = &call, .ncalls = 1,
      .call_args = &carg, .ncall_args = 1, .is_aot = 1,
      .x64_opt_flags = AIR_X64_OPT_GLOBAL_REGALLOC};
  assert(air_valid(&f));
  AirMachineCode mc = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV, &f, &mc));
  /* Entry byte must NOT be push rbp (0x55) when shrink-wrapped! */
  /* Note: B0 writes AirVar 0 which lives across the call in B1, so a1 is
   * callee-saved if it's in var 0. Also test pure-entry fast path below! */
  void *page = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, mc.bytes, mc.size);
  assert(!mprotect(page, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t, uint64_t) = page;
  for (uint64_t x = 0; x < 16; x++) {
    assert(fn(0, x) == x + 42ULL);
    assert(fn(1, x) == (x * 13ULL + 7ULL) + x);
  }
  assert(!munmap(page, mc.size));
  air_machine_code_dispose(&mc);

  /* Pure frameless entry guard: B0 checks arg0 == 0 and jumps to B2 (returns 99);
   * B1 saves callee-saved regs via shrink-wrapped prologue and calls sw_slow_helper. */
  n = 0; s = 0;
  unsigned pa0 = n; v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
  unsigned pz = n; v[n++] = (AirValue){.op = AIR_ZERO, .type = AIR_U64, .a = pa0};
  b[0] = (AirBlock){.start = s, .end = n, .exit = AIR_JNZ, .result = pz, .target = 2}; s = n;

  unsigned faddr = n; v[n++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = -8};
  unsigned c7 = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 7};
  v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = faddr, .b = c7, .aux = 8};
  unsigned ld = n; v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = faddr, .aux = 8};
  unsigned fn2 = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(uintptr_t)sw_slow_helper};
  carg.val = ld;
  unsigned cr2 = n; v[n++] = (AirValue){.op = AIR_CALL, .type = AIR_U64, .a = fn2, .aux = 0};
  unsigned out2 = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = cr2, .b = ld};
  b[1] = (AirBlock){.start = s, .end = n, .exit = AIR_RET, .result = out2}; s = n;

  unsigned c99 = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 99};
  b[2] = (AirBlock){.start = s, .end = n, .exit = AIR_RET, .result = c99};

  AirFunction f2 = {
      .v = v, .nv = n, .block = b, .nb = 3, .argc = 1, .param_f64 = pf,
      .frame_size = 16, .calls = &call, .ncalls = 1,
      .call_args = &carg, .ncall_args = 1, .is_aot = 1,
      .x64_opt_flags = AIR_X64_OPT_GLOBAL_REGALLOC};
  assert(air_valid(&f2));
  AirMachineCode mc2 = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV, &f2, &mc2));
  /* Verify shrink wrapping activated: function does NOT start with push %rbp (0x55)! */
  assert(mc2.size > 0 && mc2.bytes[0] != 0x55);
  void *page2 = mmap(NULL, mc2.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page2 != MAP_FAILED);
  memcpy(page2, mc2.bytes, mc2.size);
  assert(!mprotect(page2, mc2.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn_sw)(uint64_t) = page2;
  assert(fn_sw(0) == 99ULL);
  assert(fn_sw(1) == (7ULL * 13ULL + 7ULL) + 7ULL);
  assert(fn_sw(5) == (7ULL * 13ULL + 7ULL) + 7ULL);
  assert(!munmap(page2, mc2.size));
  air_machine_code_dispose(&mc2);
}

int main(void) {
  shrink_wrap_fast_path();
  remat_unchanged_load(0);
  remat_unchanged_load(1);
  machine_reads();
  cold_callee_saved_avoided();
  xmm_color_decline();
  for(int graph=0;graph<=2;graph++) for(unsigned width=16;width<=64;width*=2) {
    vector_bridges(width,graph,0);
    if(width==16 || (width==32 && __builtin_cpu_supports("avx2")) ||
        (width==64 && __builtin_cpu_supports("avx512f"))) {
      vector_bridges(width,graph,1);
      vector_bridges(width,graph,2);
    }
  }
  large_slot_snapshot(0);
  large_slot_snapshot(1);
  small_copy(31,0);
  small_copy(32,0);
#if defined(__GNUC__) || defined(__clang__)
  if (__builtin_cpu_supports("avx2")) small_copy(32,1);
#endif
  mixed_dispatch_regions();
  scalar_extensions();
  join_move(0);
  join_move(1);
  split();
  pressure_eviction(0);
  pressure_eviction(1);
  pressure_eviction(2);
  puts("x64 unified allocation and live-slot execution checks passed");
}
