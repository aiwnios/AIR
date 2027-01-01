/* Host-side pressure experiment. Run the actual AIR liveness + e2k allocator
 * with a reduced pool; no alternate production ABI or target CPU required. */
#include "air/air.h"
#include "../../src/e2k_alloc.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { MAX_LANES = 192, MAX_VALUES = 6 * MAX_LANES + 8, FIRST = 16 };

typedef struct {
  unsigned high, slots, stores, reloads, saves;
} Cost;

static unsigned memory_bytes(Cost c) {
  return 8 * (c.stores + c.reloads + 2*c.saves);
}

static Cost profile(const AirFunction *f, AirAllocation *a, unsigned limit, unsigned reserved) {
  AirE2kPlan plan = {0};
  assert(air_e2k_allocate(f,a,FIRST + reserved,limit,&plan));
  Cost c = {.high=plan.high,.slots=a->slots};
  for (unsigned j = 0; j < plan.ncalls; j++) c.saves += plan.calls[j].count;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = f->v + i;
    if (a->spill[i] >= 0) c.stores++;
    if (v->op == AIR_CALL) continue; /* zero-argument short calls only */
    int arity = air_mode_arity(v->op, v->aux);
    if (arity >= 1 && a->spill[v->a] >= 0) c.reloads++;
    if (arity >= 2 && a->spill[v->b] >= 0) c.reloads++;
  }
  if (a->spill[f->block[0].result] >= 0) c.reloads++;
  assert(c.high <= limit && plan.ncalls == f->ncalls);
  air_e2k_plan_dispose(&plan);
  return c;
}

/* Every lane is defined before any call, and used exactly 'uses' times
 * after all calls. A block-local accumulator keeps the result observable. */
static void simulate(unsigned lanes, unsigned calls, unsigned uses, unsigned limit) {
  AirValue v[MAX_VALUES] = {{.op=AIR_ARG,.type=AIR_U64}};
  AirCall callees[] = {{.is_short=1},{.is_short=1}};
  unsigned lane[MAX_LANES], last[MAX_VALUES];
  int reg[MAX_VALUES], spill[MAX_VALUES];
  unsigned n = 1;
  for (unsigned i = 0; i < lanes; i++) {
    v[n++] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=i+1};
    lane[i] = n;
    v[n] = (AirValue){.op=AIR_XOR,.type=AIR_U64,.a=0,.b=n-1};
    n++;
  }
  for (unsigned i = 0; i < calls; i++)
    v[n++] = (AirValue){.op=AIR_CALL,.type=AIR_U64,.aux=(int)i};
  v[n++] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=7};
  for (unsigned j = 0; j < uses; j++) {
    for (unsigned i = 0; i < lanes; i++) {
      v[n] = (AirValue){.op=AIR_ADD,.type=AIR_U64,.a=n-1,.b=lane[i]};
      n++;
    }
  }
  assert(n <= MAX_VALUES);
  AirBlock b = {.end=n,.exit=AIR_RET,.result=n-1};
  uint8_t param = 0;
  AirFunction f = {.v=v,.nv=n,.block=&b,.nb=1,.calls=callees,.ncalls=calls,
                   .argc=1,.param_f64=&param};
  AirAllocation a = {.cap=MAX_VALUES,.last=last,.reg=reg,.spill=spill};
  assert(air_valid(&f));
  air_liveness_block(&f,&a,&b);
  Cost baseline = profile(&f,&a,limit,0);
  /* A dedicated depth counter costs another GPR; count that separately
   * from a design reusing existing metadata or an implicit frame depth. */
  static const unsigned reserves[] = {0,1,2,3,4,5,8};
  for (unsigned j = 0; j < AIR_ARRAY_COUNT(reserves); j++) {
    Cost c = j ? profile(&f,&a,limit,reserves[j]) : baseline;
    if (lanes == 8 && !calls) assert(!memory_bytes(c));
    if (calls && uses == 1) assert(c.saves == 0);
    printf("%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d\n",limit,lanes,calls,uses,reserves[j],
           c.high,c.slots,c.stores,c.reloads,c.saves,memory_bytes(c),
           (int)memory_bytes(c) - (int)memory_bytes(baseline));
  }
}

int main(void) {
  static const unsigned limits[] = {64,100,128,192};
  static const unsigned lanes[] = {8,32,48,64,76,79,80,81,82,83,84,85,96,112,128,176,192};
  puts("limit,lanes,calls,uses,reserved,high,spill_slots,spill_stores,reloads,"
       "saved_gprs,modeled_bytes,extra_bytes");
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(limits); i++)
    for (unsigned j = 0; j < AIR_ARRAY_COUNT(lanes); j++)
      for (unsigned calls = 0; calls <= 2; calls++)
        for (unsigned uses = 1; uses <= 4; uses *= 2)
          simulate(lanes[j],calls,uses,limits[i]);
  return 0;
}
