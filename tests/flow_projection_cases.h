/* Compare the lowered graph index with a fresh index, including its concrete
 * (not just semantically equivalent) child/sibling order and SCC entry IDs. */
#include "air/flow_projection.h"

static void check_projection(const AirFlow *old, const AirFlowRemap *m, const AirFunction *f) {
  AirFlow projected = {0}, fresh = {0};
  assert(air_flow_build_mode(f, &projected, NULL, 0, 0));
  assert(air_flow_build_mode(f, &fresh, NULL, 0, 0) && air_flow_index(&fresh));
  assert(air_flow_project_index(old, m, &projected));
  unsigned n = fresh.n;
#define AIR_COMPARE_FLOW(field) assert(!memcmp(projected.field, fresh.field, n*sizeof *fresh.field))
  AIR_COMPARE_FLOW(idom); AIR_COMPARE_FLOW(child); AIR_COMPARE_FLOW(next);
  AIR_COMPARE_FLOW(enter); AIR_COMPARE_FLOW(leave); AIR_COMPARE_FLOW(component);
  AIR_COMPARE_FLOW(pre); AIR_COMPARE_FLOW(cyclic); AIR_COMPARE_FLOW(reachable);
  AIR_COMPARE_FLOW(queued);
#undef AIR_COMPARE_FLOW
  assert(!memcmp(projected.block, fresh.block, f->nv*sizeof *fresh.block));
  air_flow_free(&projected);
  air_flow_free(&fresh);
}

static unsigned flow_rand(unsigned *state) {
  *state = *state * 1664525u + 1013904223u;
  return *state >> 8;
}

/* Includes dead vertices pointing into loops, empty/duplicate branches,
 * irreducible loops, self edges, and split-only external entries to SCCs.
 * This is a graph oracle, not an interpreter for the generated branches. */
static void test_flow_projection_graphs(void) {
  enum { N = 14, MAX = 3*N };
  for (unsigned seed=0; seed<4096; seed++) {
    unsigned state=seed, n=2u+flow_rand(&state)%(N-1u);
    AirBlock blocks[N]={0}, lowered[MAX]={0};
    AirFunction f={.block=blocks,.nb=n,.nv=n}, out={.block=lowered};
    for (unsigned i=0; i<n; i++) {
      blocks[i].start=i; blocks[i].end=i+1;
      if ((flow_rand(&state)&7)==0) blocks[i].exit=AIR_RET;
      else {
        unsigned a=flow_rand(&state)%n,b=flow_rand(&state)%n;
        air_block_set_jnz(&blocks[i],i,a,b);
      }
    }
    AirFlow old={0};
    assert(air_flow_build_mode(&f,&old,NULL,0,0) && air_flow_index(&old));
    unsigned block[N], split[2*N]={0};
    AirFlowRemap m={.block=block,.split=split};
    for (unsigned i=0;i<n;i++) block[i]=old.reachable[i]?m.live++:AIR_FLOW_NONE;
    for (unsigned i=0; i<n; i++) {
      if (!old.reachable[i]) continue;
      unsigned k=block[i]; lowered[k]=blocks[i]; lowered[k].start=k; lowered[k].end=k+1;
      if (blocks[i].exit==AIR_RET) continue;
      unsigned dest[2];
      for (unsigned j=0;j<2;j++) {
        unsigned e=old.off[i]+j,t=old.to[e]; dest[j]=block[t];
        if (j && t==old.to[e-1]) { split[e]=split[e-1]; dest[j]=dest[j-1]; }
        else if ((seed&3u) && (flow_rand(&state)&1u)) {
          unsigned q=m.live+m.splits++;
          split[e]=q+1; dest[j]=q;
          lowered[q]=(AirBlock){.start=q,.end=q+1,.exit=AIR_JMP,.target=block[t]};
        }
      }
      air_block_set_jnz(&lowered[k],k,dest[1],dest[0]);
    }
    out.nb=out.nv=m.live+m.splits;
    check_projection(&old,&m,&out);
    /* Same counts/widths cannot justify reuse after an edge redirect. */
    if (out.nb>1 && lowered[0].exit==AIR_JNZ) {
      lowered[0].target=(lowered[0].target+1)%out.nb;
      AirFlow invalid={0};
      assert(air_flow_build_mode(&out,&invalid,NULL,0,0));
      assert(!air_flow_project_index(&old,&m,&invalid) && !invalid.idom);
      assert(air_flow_index(&invalid)); /* rejection is atomic */
      air_flow_free(&invalid);
    }
    air_flow_free(&old);
  }
}
