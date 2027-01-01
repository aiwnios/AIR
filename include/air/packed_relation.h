/* Host-side adjacency relation in native row-major 64-bit words.  Consumers
 * accumulate directed rows (e.g. definition versus live-after) without
 * expanding them into pairs. Close both directions once before coloring.
 * Padding bits are zero; stride may exceed ceil(rows/64) (e.g. AirCoproc).
 * The ownership, eligibility and diagonal convention remain the caller's. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Read-only native row view. AirCoproc publishes uint64_t rows[4]; do not
 * flatten through a subarray, mutate borrowed output or repack to stride. */
typedef struct {
  const uint64_t *flat;
  const uint64_t (*fixed4)[4];
  unsigned stride;
} AirRelationView;

static inline const uint64_t *air_relation_row(AirRelationView v,unsigned r) {
  return v.fixed4 ? v.fixed4[r] : v.flat+(size_t)r*v.stride;
}

/* Shape gate, not a legality decision. Sparse/small cases retain eager
 * symmetric insertion; higher-density AOT rows use delayed closure. */
static inline int air_relation_defer(unsigned rows, unsigned values) {
  return rows >= 64u && rows <= values / 4u;
}

/* Insert d x live; eager mode also inserts live x d. For delayed mode
 * require one close_symmetric after all inserts. Input padding is zero. */
static inline void air_relation_join_live(uint64_t *a, unsigned stride, unsigned words,
                                          unsigned d, const uint64_t *live, int deferred) {
  uint64_t *row=a+(size_t)d*stride;
  for(unsigned w=0;w<words;w++) {
    row[w]|=live[w];
    if(!deferred) {
      const uint64_t bit=UINT64_C(1)<<(d&63u);
      for(uint64_t m=live[w];m;m&=m-1u)
        a[(size_t)((w<<6)+(unsigned)__builtin_ctzll(m))*stride+(d>>6)]|=bit;
    }
  }
}

static inline void air_relation_transpose64(uint64_t a[64]) {
  static const uint64_t mask[6] = {
    UINT64_C(0x5555555555555555), UINT64_C(0x3333333333333333),
    UINT64_C(0x0f0f0f0f0f0f0f0f), UINT64_C(0x00ff00ff00ff00ff),
    UINT64_C(0x0000ffff0000ffff), UINT64_C(0x00000000ffffffff)
  };
  for (unsigned l=0, d=1; l<6; ++l,d*=2) {
    for (unsigned base=0; base<64; base+=2*d)
      for (unsigned i=base; i<base+d; ++i) {
        uint64_t x=((a[i]>>d)^a[i+d])&mask[l];
        a[i]^=x<<d;
        a[i+d]^=x;
      }
  }
}

/* Dense tile: transpose the forward rectangle, join it to the reverse one,
 * then transpose the joined rectangle back. A diagonal tile needs one
 * transpose only. No target ISA required; no representation conversion. */
static inline void air_relation_close_dense_tile(uint64_t *a, unsigned stride,
                                                 unsigned rb, unsigned cb,
                                                 unsigned nr, unsigned nc) {
  uint64_t t[64]={0};
  uint64_t *u=a+(size_t)rb*stride+(cb>>6);
  for(unsigned i=0;i<nr;i++) t[i]=u[(size_t)i*stride];
  air_relation_transpose64(t);
  if(rb==cb) {
    for(unsigned i=0;i<nr;i++) u[(size_t)i*stride]|=t[i];
    return;
  }
  uint64_t *v=a+(size_t)cb*stride+(rb>>6);
  for(unsigned i=0;i<nc;i++) v[(size_t)i*stride]=t[i]|=v[(size_t)i*stride];
  air_relation_transpose64(t);
  for(unsigned i=0;i<nr;i++) u[(size_t)i*stride]=t[i];
}

static inline void air_relation_close_sparse(uint64_t *a, unsigned n, unsigned stride) {
  const unsigned words=(n+63u)>>6;
  for(unsigned i=0;i<n;i++) {
    uint64_t *row=a+(size_t)i*stride;
    uint64_t bit=UINT64_C(1)<<(i&63u);
    for(unsigned w=0;w<words;w++)
      for(uint64_t m=row[w];m;m&=m-1u)
        a[(size_t)((w<<6)+(unsigned)__builtin_ctzll(m))*stride+(i>>6)]|=bit;
  }
}

static inline void air_relation_close_symmetric(uint64_t *a, unsigned n, unsigned stride) {
  const unsigned words=(n+63u)>>6;
  /* Small/sparse sets are cheaper to enumerate. Probe spread-out rows; this
   * estimate affects cost only. A high-density sample selects exact tile
   * closure rather than pairwise scatter. */
  unsigned dense=0;
  if(n>=32u) {
    unsigned score=0;
    for(unsigned j=0;j<8u;j++) {
      const uint64_t *r=a+(size_t)((size_t)j*(n-1u)/7u)*stride;
      for(unsigned w=0;w<words;w++)score+=(unsigned)__builtin_popcountll(r[w]);
    }
    dense=score>=(n+3u)/4u;
  }
  if(!dense) {air_relation_close_sparse(a,n,stride);return;}
  for(unsigned rb=0;rb<n;rb+=64u) {
    unsigned nr=n-rb<64u?n-rb:64u;
    for(unsigned cb=rb;cb<n;cb+=64u)
      air_relation_close_dense_tile(a,stride,rb,cb,nr,n-cb<64u?n-cb:64u);
  }
}
