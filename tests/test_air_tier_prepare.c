#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#include "../src/tier_prepare.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
  uint8_t *base;
  size_t size;
} Code;

typedef struct {
  pthread_t owner;
  const AirTier1Body *expected;
  unsigned attempts, allocs, frees, flushes, compares, promotes;
  int deny_alloc;
} Host;

typedef struct {
  AirFunction snapshot;
  AirTier1Body body;
  atomic_int ready;
  atomic_int go;
  int sched_mode;
} Work;

static void *alloc_code(void *ctx, size_t size, size_t align,
                         uint8_t **rw_out, void **exec_out) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  ++h->attempts;
  if (h->deny_alloc) return NULL;
  Code *c = malloc(sizeof *c);
  assert(c && align <= 4096);
  c->size = size;
  c->base = mmap(NULL, size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(c->base != MAP_FAILED);
  ++h->allocs;
  *rw_out = c->base;
  *exec_out = c->base;
  return c;
}

static void free_code(void *ctx, void *handle) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  Code *c = handle;
  assert(munmap(c->base, c->size) == 0);
  free(c);
  ++h->frees;
}

static void flush_code(void *ctx, uint8_t *rw, void *exec, size_t size) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  assert(rw == exec && mprotect(rw, size, PROT_READ | PROT_EXEC) == 0);
  ++h->flushes;
}

static int patch_relocs(void *ctx, uint8_t *base, const void *exec,
                        size_t code_off, size_t veneer_off, size_t data_off,
                        const AirReloc *relocs, size_t nrelocs,
                        AirTierDataBlob *blobs, size_t nblobs,
                        size_t *extra_veneer, int *need_retry) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  *extra_veneer = 0;
  *need_retry = 0;
  (void)exec;
  (void)veneer_off;
  if (!h->expected) return 1;
  const AirTier1Body *body = h->expected;
  assert(body->relocs.count == nrelocs && body->code.size <= 1024);
  uint8_t expected[1024];
  memcpy(expected, body->code.bytes, body->code.size);
  for (size_t i = 0; i < nrelocs; ++i) {
    const AirReloc *r = &relocs[i], *w = &body->relocs.items[i];
    assert(r->kind == w->kind && r->site == w->site && r->id == w->id &&
           r->addend == w->addend && r->count == w->count);
    assert(r->kind == AIR_RELOC_X64_DATA && r->id < nblobs &&
           body->code.size >= 4 && r->site <= body->code.size - 4);
    /* tier_publish has already applied the one internal RIP relocation.
     * Reconstruct it independently, then compare every body byte. */
    int64_t d = (int64_t)data_off + (int64_t)blobs[r->id].off + r->addend
                - (int64_t)code_off - (int64_t)r->site - 4;
    assert(d >= INT32_MIN && d <= INT32_MAX);
    uint32_t bits = (uint32_t)d;
    for (unsigned j = 0; j < 4; ++j) expected[r->site + j] = (uint8_t)(bits >> (j * 8));
  }
  assert(memcmp(expected, base + code_off, body->code.size) == 0);
  ++h->compares;
  return 1;
}

static void promoted(void *ctx, const char *name, uint8_t from, uint8_t to,
                     void *exec, const AirTierPromoteStats *stats) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  assert(from == 0 && to == 1 && exec && !strcmp(name, "frozen-t1"));
  assert(h->allocs == 2 && h->flushes == 2 && h->compares == 1);
  assert(h->expected && stats->code_bytes == h->expected->stats.code_bytes);
  assert(stats->ssa.folds == h->expected->stats.ssa.folds &&
         stats->sched.blocks_reordered == h->expected->stats.sched.blocks_reordered);
  ++h->promotes;
}

static void *prepare(void *arg) {
  Work *w = arg;
  atomic_store_explicit(&w->ready, 1, memory_order_release);
  while (!atomic_load_explicit(&w->go, memory_order_acquire)) sched_yield();
  assert(air_tier1_prepare_body(AIR_TARGET_X64_SYSV, w->sched_mode,
                               &w->snapshot, &w->body));
  return NULL;
}

static uint64_t call(void *entry, uint64_t arg) {
  uint64_t (*fn)(uint64_t);
  assert(sizeof fn == sizeof entry);
  memcpy(&fn, &entry, sizeof fn);
  return fn(arg);
}

static void check(int use_blob, int sched_mode, int deny_owner_publication) {
  const uint64_t magic = UINT64_C(0xe4340183facba421);
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=magic},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=2},
  };
  if (use_blob) {
    val[1] = (AirValue){.op=AIR_DATA_ADDR, .type=AIR_U64};
    val[2] = (AirValue){.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8};
  }
  AirBlock blk[] = {{.end=use_blob ? 4u : 3u, .exit=AIR_RET,
                     .result=use_blob ? 3u : 2u}};
  uint8_t pf64[1] = {0};
  AirFunction f = {AIR_LITERAL(val, blk), .param_f64=pf64, .argc=1};
  f.nv = blk[0].end;
  AirTierDataBlob blob = {.len=sizeof magic, .align=8, .bytes=(const uint8_t *)&magic};
  AirTierConfig cfg = {.t0_threshold=10000, .t1_threshold=10000, .name="frozen-t1",
                       .t1_sched_mode=sched_mode, .enable_live_pgo=-1};
  Host h = {.owner=pthread_self()};
  AirTierHost host = {.ctx=&h, .alloc_code=alloc_code, .free_code=free_code,
                      .flush_code=flush_code, .patch_relocs=patch_relocs,
                      .on_promote=promoted};
  AirTierEntry *te = air_tier_compile(AIR_TARGET_X64_SYSV, &f, use_blob ? &blob : NULL,
                                      use_blob ? 1u : 0u, &cfg, &host, NULL);
  assert(te && h.allocs == 1 && h.flushes == 1 && h.promotes == 0);
  void *stub = air_tier_entry_code(te), *old_target = air_tier_entry_target(te);
  Work w = {.sched_mode=sched_mode};
  atomic_init(&w.ready, 0);
  atomic_init(&w.go, 0);
  assert(air_function_clone(&f, &w.snapshot));
  pthread_t worker;
  assert(pthread_create(&worker, NULL, prepare, &w) == 0);
  while (!atomic_load_explicit(&w.ready, memory_order_acquire)) sched_yield();
  for (unsigned i = 0; i < 32; ++i) assert(call(stub, i) == magic + i);
  atomic_store_explicit(&w.go, 1, memory_order_release);
  for (unsigned i = 0; i < 32; ++i) assert(call(stub, UINT64_MAX - i) == magic - i - 1);
  assert(pthread_join(worker, NULL) == 0);
  assert(w.body.code.size && w.body.relocs.count == (use_blob ? 1u : 0u));
  assert(air_tier_entry_level(te) == 0 && air_tier_entry_target(te) == old_target);
  assert(h.allocs == 1 && h.flushes == 1 && h.promotes == 0); /* no host calls on worker */
  air_function_free(&w.snapshot);

  /* Keep the production path synchronous. It regenerates and publishes
   * the same body through its own call, and only the owner may invoke hooks. */
  h.expected = &w.body;
  h.deny_alloc = deny_owner_publication;
  assert(air_tier_promote(te, 1) == !deny_owner_publication);
  assert(h.attempts == 2);
  assert(h.allocs == (deny_owner_publication ? 1u : 2u));
  assert(h.compares == (deny_owner_publication ? 0u : 1u));
  assert(h.promotes == (deny_owner_publication ? 0u : 1u));
  assert(air_tier_entry_level(te) == (deny_owner_publication ? 0u : 1u));
  for (unsigned i = 0; i < 64; ++i) assert(call(stub, i) == magic + i);
  air_tier_entry_free(te);
  assert(h.frees == h.allocs);
  air_tier1_body_dispose(&w.body);
}

/* Forward slot facts must agree at the first diamond. The second diamond
 * computes another slot from the incoming constant; reverse slot numbering
 * prevents the legacy per-slot SSA walk from seeing the complete chain in
 * one pass. Volatile stores keep both actual branch paths observable. */
static void check_forward_slots(int mode_case) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=13},
    {.op=AIR_VSET,.type=AIR_U64,.a=5,.imm=2},
    {.op=AIR_STORE,.type=AIR_U64,.a=4,.b=3,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=13},
    {.op=AIR_VSET,.type=AIR_U64,.a=10,.imm=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=2},
    {.op=AIR_XOR,.type=AIR_U64,.a=8,.b=12},
    {.op=AIR_STORE,.type=AIR_U64,.a=9,.b=13,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_VGET,.type=AIR_U64,.imm=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},
    {.op=AIR_MUL,.type=AIR_U64,.a=15,.b=16},
    {.op=AIR_VSET,.type=AIR_U64,.a=17,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=2},
    {.op=AIR_AND,.type=AIR_U64,.a=19,.b=20},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=9},
    {.op=AIR_ADD,.type=AIR_U64,.a=23,.b=24},
    {.op=AIR_VSET,.type=AIR_U64,.a=25},
    {.op=AIR_LOAD,.type=AIR_U64,.a=22,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_XOR,.type=AIR_U64,.a=27,.b=24},
    {.op=AIR_STORE,.type=AIR_U64,.a=22,.b=28,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=9},
    {.op=AIR_ADD,.type=AIR_U64,.a=31,.b=32},
    {.op=AIR_VSET,.type=AIR_U64,.a=33},
    {.op=AIR_LOAD,.type=AIR_U64,.a=30,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ADD,.type=AIR_U64,.a=35,.b=32},
    {.op=AIR_STORE,.type=AIR_U64,.a=30,.b=36,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=38,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_ADD,.type=AIR_U64,.a=39,.b=40}
  };
  if(mode_case==1)v[10].imm=24;
  if(mode_case==2){
    /* The inherited constant makes the second branch always true.
       Its dead arm must not keep an otherwise unread slot home. */
    v[19]=(AirValue){.op=AIR_IMM,.type=AIR_U64};
    v[20].imm=39;
    v[21]=(AirValue){.op=AIR_ICMP,.type=AIR_U64,.a=17,.b=20,.aux=AIR_CC_EQ};
  }
  AirBlock b[]={
    {.start=0,.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=8,.exit=AIR_JMP,.target=3},
    {.start=8,.end=15,.exit=AIR_JMP,.target=3},
    {.start=15,.end=22,.exit=AIR_JNZ,.result=21,.target=5},
    {.start=22,.end=30,.exit=AIR_JMP,.target=6},
    {.start=30,.end=38,.exit=AIR_JMP,.target=6},
    {.start=38,.end=42,.exit=AIR_RET,.result=41}
  };
  AirVar vars[]={{.type=AIR_U64,.uses=16},{.type=AIR_U64,.uses=16},
                 {.type=AIR_U64,.uses=16}};
  uint8_t pf[2]={0};
  AirFunction f={AIR_LITERAL(v,b),.vars=vars,.nvars=3,.varcap=3,
                 .param_f64=pf,.param_cap=2,.argc=2};
  AirTier1Body body[2]={{0}};
  const char *old=getenv("AIR_T1_ACYCLIC_CONST_TRIAL");
  char *saved=old?strdup(old):NULL;
  for(unsigned mode=0;mode<2;++mode){
    assert(!setenv("AIR_T1_ACYCLIC_CONST_TRIAL",mode?"1":"0",1));
    AirFunction copy={0};
    assert(air_function_clone(&f,&copy));
    assert(air_tier1_prepare_body(AIR_TARGET_X64_SYSV,0,&copy,&body[mode]));
    assert(!body[mode].relocs.count);
    if(mode_case==2&&mode)assert(copy.nvars==0);
    void *p=mmap(NULL,body[mode].code.size,PROT_READ|PROT_WRITE,
                 MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(p!=MAP_FAILED);
    memcpy(p,body[mode].code.bytes,body[mode].code.size);
    assert(!mprotect(p,body[mode].code.size,PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t,uint64_t*);
    memcpy(&fn,&p,sizeof fn);
    for(uint64_t j=0;j<256;++j){
      uint64_t x=j*UINT64_C(0x9e3779b97f4a7c15),mem=0;
      uint64_t want=(x&1)?x^2:x;
      want=(mode_case==2||(x&2))?want+9:want^9;
      assert(fn(x,&mem)==(13+(mode_case==1&&(x&1)?11:0))*3+9+want);
      assert(mem==want);
    }
    assert(!munmap(p,body[mode].code.size));
    air_function_free(&copy);
  }
  if(mode_case==1){
    assert(body[0].code.size==body[1].code.size);
    assert(!memcmp(body[0].code.bytes,body[1].code.bytes,body[0].code.size));
  }else{
    assert(body[1].code.size<=body[0].code.size);
  }
  for(unsigned i=0;i<2;++i)air_tier1_body_dispose(&body[i]);
  if(saved){assert(!setenv("AIR_T1_ACYCLIC_CONST_TRIAL",saved,1));free(saved);}
  else assert(!unsetenv("AIR_T1_ACYCLIC_CONST_TRIAL"));
}

/* Placement uses an opaque allocation handle, not the shifted executable
 * prefix. Check all four ordinary arena residues, a deliberately unaligned
 * T1 allocation fallback, guard bytes, and the actual countdown slowpath. */
typedef struct {
  uint8_t *base[4];
  size_t size[4];
  unsigned allocs, frees, residue, misalign;
} FetchHost;
typedef struct { FetchHost *host; unsigned i; } FetchHandle;
static void *fetch_alloc(void *ctx,size_t n,size_t align,uint8_t **rw,void **exec) {
  FetchHost *h=ctx;
  unsigned i=h->allocs++;
  assert(i<4 && align<=16 && n+64<=4096);
  uint8_t *p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memset(p,0xcc,4096);
  h->base[i]=p;h->size[i]=n;
  FetchHandle *handle=malloc(sizeof *handle);
  assert(handle);*handle=(FetchHandle){h,i};
  *rw=*exec=p+h->residue+(i==1?h->misalign:0);
  return handle;
}
static void fetch_free(void *ctx,void *opaque) {
  FetchHost *h=ctx;FetchHandle *handle=opaque;
  assert(handle->host==h&&h->base[handle->i]);
  assert(!munmap(h->base[handle->i],4096));
  h->base[handle->i]=NULL;h->frees++;free(handle);
}
static void fetch_flush(void *ctx,uint8_t *rw,void *exec,size_t n) {
  FetchHost *h=ctx;assert(rw==exec);
  unsigned i=h->allocs-1,off=h->residue+(i==1?h->misalign:0);
  uint8_t *p=h->base[i];
  assert(rw==p+off&&n==h->size[i]);
  for(unsigned j=0;j<off;j++)assert(p[j]==0xcc);
  for(size_t j=off+n;j<4096;j++)assert(p[j]==0xcc);
  assert(!mprotect(p,4096,PROT_READ|PROT_EXEC));
}
static uint64_t fetch_call(void *entry,uint64_t x) {
  uint64_t(*fn)(uint64_t,uint64_t);
  memcpy(&fn,&entry,sizeof fn);return fn(x,0);
}
static void check_fetch_placement(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},
    {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=20},
    {.op=AIR_ADD,.type=AIR_U64,.a=3,.b=4},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=33},
    {.op=AIR_MUL,.type=AIR_U64,.a=6,.b=7}
  };
  AirBlock b[]={
    {.start=0,.end=3,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=3,.end=6,.exit=AIR_RET,.result=5},
    {.start=6,.end=9,.exit=AIR_RET,.result=8}
  };
  uint8_t pf[2]={0};
  AirFunction f={AIR_LITERAL(v,b),.argc=2,.param_cap=2,.param_f64=pf};
  AirTierConfig cfg={.t0_threshold=100,.t1_threshold=3,.enable_live_pgo=-1,
                     .vectorize_loops=-1,.cross_ssa=-1};
  AirFunction copy={0};AirTier1Body body={0};
  assert(air_function_clone(&f,&copy));
  assert(air_tier1_prepare_body(AIR_TARGET_X64_SYSV,0,&copy,&body));
  assert(!body.relocs.count);
  const char *old=getenv("AIR_T1_FETCH_LAYOUT_TRIAL");
  char *saved=old?strdup(old):NULL;
  unsigned shifts=0;
  for(unsigned mode=0;mode<2;mode++) {
    assert(!setenv("AIR_T1_FETCH_LAYOUT_TRIAL",mode?"1":"0",1));
    for(unsigned mis=0;mis<=8;mis+=8)for(unsigned residue=0;residue<64;residue+=16) {
      FetchHost h={.residue=residue,.misalign=mis};
      AirTierHost host={.ctx=&h,.alloc_code=fetch_alloc,
                        .free_code=fetch_free,.flush_code=fetch_flush};
      AirTierEntry *te=air_tier_compile(AIR_TARGET_X64_SYSV,&f,NULL,0,&cfg,&host,NULL);
      assert(te&&air_tier_promote(te,1)&&h.allocs==2);
      uint8_t *prefix=air_tier_entry_target(te),*base=h.base[1]+residue+mis;
      assert(prefix>=base&&prefix<=base+16&&h.size[1]>=(size_t)(prefix-base)+32+body.code.size);
      if(!mode||mis)assert(prefix==base);
      if(prefix!=base)++shifts;
      assert(!memcmp(prefix+32,body.code.bytes,body.code.size));
      for(uint64_t j=0;j<64;j++){
        uint64_t x=j*UINT64_C(0x9e3779b97f4a7c15),want=(x&7)?x*33:x+20;
        assert(fetch_call(prefix+32,x)==want);
      }
      for(uint64_t j=0;j<64;j++){
        uint64_t x=j*UINT64_C(0x9e3779b97f4a7c15),want=(x&7)?x*33:x+20;
        assert(fetch_call(air_tier_entry_code(te),x)==want);
      }
      assert(air_tier_entry_level(te)==2);
      air_tier_entry_free(te);assert(h.allocs==h.frees);
    }
  }
  assert(shifts>0);
  if(saved){assert(!setenv("AIR_T1_FETCH_LAYOUT_TRIAL",saved,1));free(saved);}
  else assert(!unsetenv("AIR_T1_FETCH_LAYOUT_TRIAL"));
  air_tier1_body_dispose(&body);air_function_free(&copy);
}

int main(void) {
  check_fetch_placement();
  check_forward_slots(0);
  check_forward_slots(1);
  check_forward_slots(2);
  for (int use_blob = 0; use_blob <= 1; ++use_blob) {
    check(use_blob, -1, 0);
    check(use_blob, 0, 0);
    check(use_blob, AIR_SCHED_MODE_EGRAPH, 0);
    check(use_blob, 0, 1);
  }
  puts("Tier-1 prepare/owner finish: independent worker, bytes/relocs, and failure parity");
  return 0;
}
#else
int main(void) { return 0; }
#endif
