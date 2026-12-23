#undef NDEBUG
#include <assert.h>
#include "air/risc64_layout.h"

/* Standalone's sparse fixups and the embedded debug path must emit the
 * same branches. Cross the initial label-vector capacity, and include
 * dead labels that are not to be added to the sparse vector. */
static void labels(int rv) {
  enum { N = 12 };
  AirValue v[2*N+1] = {0};
  AirBlock b[N+1] = {0};
  for (unsigned i = 0; i < N; i++) {
    v[2*i] = (AirValue){.op=AIR_LADDR,.type=AIR_I64,.aux=N};
    v[2*i+1] = (AirValue){.op=AIR_LADDR,.type=AIR_I64,.aux=i+1};
    b[i] = (AirBlock){.start=2*i,.end=2*i+2,.exit=AIR_JMPI,.result=2*i+1};
  }
  v[2*N] = (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=42};
  b[N] = (AirBlock){.start=2*N,.end=2*N+1,.exit=AIR_RET,.result=2*N};
  AirFunction f = {.v=v,.nv=2*N+1,.block=b,.nb=N+1};
  AirAllocation a = {0};
  unsigned last[2*N+1] = {0};
  int reg[2*N+1] = {0}, spill[2*N+1] = {0};
  a.last = last; a.reg = reg; a.spill = spill; a.cap = 2*N+1;
  AirOffsets dense = {0}, sparse = {0};
  AirRiscCode x = {.rv=rv}, y = {.rv=rv};
  const char *why = NULL;
  assert(air_valid(&f));
  /* The layout, not the optimizer, is under test: keep the computed jumps
   * so every label stays referenced. */
  for (unsigned k = 0; k < f.nb; k++) air_liveness_block(&f, &a, &b[k]);
  assert(risc_generate_mode(&f,&a,&dense,&x,&why,0,1));
  assert(risc_generate_mode(&f,&a,&sparse,&y,&why,0,0));
  assert(dense.value && dense.nlabels == 0 && !sparse.value && sparse.nlabels == N);
  assert(x.len == y.len && !memcmp(x.bytes,y.bytes,x.len));
  for (unsigned i = 0; i < N; i++)
    assert(sparse.labels[i].site == dense.value[2*i+1] && sparse.labels[i].target == i+1);
  free(dense.value); free(dense.block); free(dense.end); free(dense.blob_refs);
  free(sparse.labels); free(sparse.block); free(sparse.end); free(sparse.blob_refs);
  free(x.bytes); free(y.bytes);
}
int main(void) {
  labels(0);
  labels(1);
}
