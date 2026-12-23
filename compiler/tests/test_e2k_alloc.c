#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "air/air.h"
#include "air/e2k.h"
#include "../src/e2k_alloc.h"

#define ARG(n) {.op=AIR_ARG,.type=AIR_I64,.imm=(n)}
#define ADD(x,y) {.op=AIR_ADD,.type=AIR_I64,.a=(x),.b=(y)}
#define CALLN(n) {.op=AIR_CALL,.type=AIR_I64,.aux=(n)}

static void init(const AirFunction *f, AirAllocation *a) {
  assert(air_valid(f));
  a->cap = f->nv;
  a->reg = calloc(f->nv, sizeof *a->reg);
  a->spill = calloc(f->nv, sizeof *a->spill);
  a->last = calloc(f->nv, sizeof *a->last);
  assert(!f->nv || (a->reg && a->spill && a->last));
  for (unsigned k = 0; k < f->nb; ++k)
    air_liveness_block(f, a, &f->block[k]);
}

static void release(AirAllocation *a, AirE2kPlan *p) {
  free(a->reg);
  free(a->spill);
  free(a->last);
  *a = (AirAllocation){0};
  air_e2k_plan_dispose(p);
}

/* Independently replay the interval invariant at every definition/call.
 * Include the endpoints explicitly: a dying operand can share the result's
 * register but is NOT a live-through across that instruction. */
static void verify(const AirFunction *f, const AirAllocation *a,
                   const AirE2kPlan *p, unsigned first, unsigned limit) {
  unsigned high = first, saves = 0, calls = 0, slots = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; ++i) {
      const AirE2kCallLive *live = air_e2k_call_live(p, i);
      int is_call = a->last[i] && f->v[i].op == AIR_CALL;
      assert(!!live == is_call);
      unsigned count = 0;
      uint64_t mask[3] = {0};
      for (unsigned j = b->start; j < i; ++j) {
        if (a->last[j] <= i + 1) continue;
        if (a->reg[j] >= 0) {
          unsigned r = (unsigned)a->reg[j];
          assert(a->reg[i] != a->reg[j]);
          mask[r / 64] |= UINT64_C(1) << (r % 64);
          ++count;
        } else if (a->spill[j] >= 0)
          assert(a->spill[i] != a->spill[j]);
      }
      if (live) {
        ++calls;
        assert(live->at == i && live->count == count);
        assert(!memcmp(live->regs, mask, sizeof mask));
        if (count > saves) saves = count;
      }
      int needs = a->last[i] > i + 1 && f->v[i].op != AIR_IMM;
      assert((a->reg[i] >= 0) + (a->spill[i] >= 0) == needs);
      if (a->reg[i] >= 0) {
        unsigned r = (unsigned)a->reg[i];
        assert(r >= first && r < limit);
        if (high <= r) high = r + 1;
      }
      if (a->spill[i] >= 0 && slots <= (unsigned)a->spill[i])
        slots = (unsigned)a->spill[i] + 1;
    }
  }
  assert(p->high == high && p->call_slots == saves && p->ncalls == calls);
  assert(a->slots == slots);
}

static void pressure(void) {
  /* No fixed reservation per call. Call 3 uses many short-lived inputs
   * while only v[1] survives; v[0] (one final use, three calls) spills.
   * v[2] is a rematerialized literal. Reusing the first call descriptor
   * must not conflate distinct per-site masks or vararg-count operands. */
  AirValue v[] = {ARG(0), ARG(1), {.op=AIR_IMM,.imm=5},
                  CALLN(0), ADD(1,1), CALLN(1), ADD(4,5), CALLN(0),
                  ADD(6,7), ADD(1,1), ADD(8,9), ADD(10,0), ADD(11,2)};
  AirCall calls[] = {{.is_short=1,.nargs=3,.has_vargc_val=1,.vargc_val=1},
                     {.is_short=1,.nargs=1,.arg_start=3}};
  AirCallArg args[] = {{.val=1},{.val=1},{.val=2},{.val=3}};
  AirBlock b = {.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=12};
  AirFunction f = {.v=v,.nv=b.end,.block=&b,.nb=1,.argc=2,
                   .calls=calls,.ncalls=2,.call_args=args,.ncall_args=4};
  AirAllocation a = {0};
  AirE2kPlan p = {0};
  init(&f,&a);
  assert(air_e2k_allocate(&f,&a,16,104,&p));
  verify(&f,&a,&p,16,104);
  assert(a.spill[0] >= 0 && a.reg[1] >= 16);
  assert(a.reg[2] < 0 && a.spill[2] < 0);
  assert(air_e2k_call_live(&p,3)->count == 1 && p.high < 24);
  assert(!air_e2k_call_live(&p, f.nv));
  air_e2k_plan_dispose(&p);
  assert(air_e2k_allocate(&f,&a,16,16,&p));
  verify(&f,&a,&p,16,16);
  assert(!p.call_slots && a.slots < 10);
  release(&a,&p);
}

static void banks(void) {
  /* Reach the end of the based bank, then overflow by six live definitions.
   * Values have two actual uses after the call so preserving them pays. */
  enum { N = 182 };
  AirValue v[3 * N + 1];
  unsigned n = 0;
  for (unsigned i = 0; i < N; ++i) v[n++] = (AirValue)ARG(i);
  v[n++] = (AirValue)CALLN(0);
  for (unsigned i = 0; i < N; ++i) {
    v[n] = (AirValue)ADD(i,i);
    v[n+1] = (AirValue)ADD(n-1,n);
    n += 2;
  }
  AirCall c = {.is_short=1};
  AirBlock b = {.end=n,.exit=AIR_RET,.result=n-1};
  AirFunction f = {.v=v,.nv=n,.block=&b,.nb=1,.argc=N,.calls=&c,.ncalls=1};
  AirAllocation a = {0};
  AirE2kPlan p = {0};
  init(&f,&a);
  assert(air_e2k_allocate(&f,&a,16,192,&p));
  verify(&f,&a,&p,16,192);
  assert(p.high == 192 && p.call_slots >= 170 && p.call_slots <= 176);
  assert(p.calls[0].regs[2] && a.slots >= 6);
  release(&a,&p);
}

static unsigned rng = 74;
static unsigned rnd(void) {
  rng = rng * 1664525u + 1013904223u;
  return rng;
}

static void stress(void) {
  enum { N = 256, B = 4 };
  for (unsigned trial = 0; trial < 400; ++trial) {
    AirValue v[N];
    AirBlock blocks[B];
    AirCall calls[N];
    AirCallArg args[N*3];
    unsigned ncalls = 0, nargs = 0;
    for (unsigned k = 0; k < B; ++k) {
      unsigned start=k*(N/B), end=start+N/B;
      /* Track which block-local ids define a result: STORE defines none, so
       * neither operands nor the block result may name one. */
      uint64_t defined=0;
      for (unsigned i = start; i < end; ++i) {
        if (i < start+6) {
          v[i]=(AirValue)ARG(i-start);
          defined|=UINT64_C(1)<<(i-start);
          continue;
        }
        unsigned x, y, z;
        do x=start+rnd()%(i-start); while(!((defined>>(x-start))&1));
        do y=start+rnd()%(i-start); while(!((defined>>(y-start))&1));
        do z=start+rnd()%(i-start); while(!((defined>>(z-start))&1));
        switch (rnd() % 11) {
        case 0:
          v[i]=(AirValue){.op=AIR_IMM,.imm=rnd()};
          defined|=UINT64_C(1)<<(i-start);
          break;
        case 1:
          calls[ncalls]=(AirCall){.arg_start=nargs,.nargs=3,
                                  .has_vargc_val=1,.vargc_val=y};
          args[nargs++]=(AirCallArg){.val=x};
          args[nargs++]=(AirCallArg){.val=y};
          args[nargs++]=(AirCallArg){.val=z};
          v[i]=(AirValue){.op=AIR_CALL,.a=x,.aux=(int)ncalls++};
          defined|=UINT64_C(1)<<(i-start);
          break;
        case 2:
          v[i]=(AirValue){.op=AIR_SELECT,.a=x,.b=y,.c=z};
          defined|=UINT64_C(1)<<(i-start);
          break;
        case 3:
          v[i]=(AirValue){.op=AIR_STORE,.a=x,.b=y,.aux=8};
          break;
        default:
          v[i]=(AirValue)ADD(x,y);
          defined|=UINT64_C(1)<<(i-start);
        }
      }
      unsigned result=end-1;
      while (result > start && !((defined>>(result-start))&1)) --result;
      blocks[k]=(AirBlock){.start=start,.end=end,.result=result,
                          .exit=k+1 == B ? AIR_RET : AIR_JNZ,.target=0};
    }
    AirFunction f = {.v=v,.nv=N,.block=blocks,.nb=B,.argc=6,.calls=calls,
                     .ncalls=ncalls,.call_args=args,.ncall_args=nargs};
    AirAllocation a = {0};
    AirE2kPlan p = {0};
    init(&f,&a);
    unsigned first = rnd() % 155, limit = first + rnd() % 32;
    unsigned flags = (trial & 1) ? AIR_E2K_OPT_ALLOC_RR : 0;
    assert(air_e2k_allocate_ex(&f,&a,first,limit,flags,&p));
    verify(&f,&a,&p,first,limit);
    release(&a,&p);
  }
}

static void round_robin(void) {
  /* Sequential short-lived temporaries should receive distinct GPRs under
   * AIR_E2K_OPT_ALLOC_RR instead of colliding on r16, avoiding WAW/WAR. */
  AirValue v[24];
  v[0] = (AirValue)ARG(0);
  v[1] = (AirValue)ARG(1);
  for (unsigned i = 2; i < 22; i += 2) {
    v[i] = (AirValue)ADD(0, 1);
    v[i + 1] = (AirValue){.op=AIR_STORE,.a=0,.b=i,.aux=8};
  }
  v[22] = (AirValue)ADD(0, 1);
  v[23] = (AirValue)ADD(22, 1);
  AirBlock b = {.end=24,.exit=AIR_RET,.result=23};
  AirFunction f = {.v=v,.nv=24,.block=&b,.nb=1,.argc=2};
  AirAllocation a = {0};
  AirE2kPlan p = {0};
  init(&f,&a);
  assert(air_e2k_allocate_ex(&f,&a,16,192,AIR_E2K_OPT_ALLOC_RR,&p));
  verify(&f,&a,&p,16,192);
  /* Consecutive independent definitions must not reuse the same GPR. */
  for (unsigned i = 2; i < 12; i += 2)
    assert(a.reg[i] != a.reg[i + 2]);
  release(&a,&p);
}

int main(void) {
  AirBlock b = {.exit=AIR_TRAP};
  AirFunction f = {.block=&b,.nb=1};
  AirAllocation a = {0};
  AirE2kPlan p = {0};
  assert(air_e2k_allocate(&f,&a,16,16,&p));
  assert(p.high == 16 && !p.ncalls && !a.slots);
  assert(!air_e2k_allocate(&f,&a,24,16,&p));
  assert(!air_e2k_allocate(&f,&a,16,193,&p));
  air_e2k_plan_dispose(&p);
  pressure();
  banks();
  round_robin();
  stress();
  puts("E2K_ALLOC_PASS 400 randomized multiblock functions, pressure and based-bank cases");
}
