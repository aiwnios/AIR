/* Fixed-width integer phis attached to an already-validated CIR diamond.
 * Producers retain language-specific alias/type proofs; the descriptor
 * owns only source IDs, definition/access coordinates and owner blocks. */
#pragma once
#include "air/cir_cfg_diamond.h"

#ifndef AIR_EXPERIMENTAL_SHARED_CIR_PHI
#define AIR_EXPERIMENTAL_SHARED_CIR_PHI 0
#endif
#if AIR_EXPERIMENTAL_SHARED_CIR_PHI && !AIR_EXPERIMENTAL_SHARED_CIR_CFG
#error "AIR_EXPERIMENTAL_SHARED_CIR_PHI requires the shared diamond adapter"
#endif

/* Storage type is a semantic property of the phi. The current native
 * adapters carry canonical sign/zero-extended words, not subword AIR slots. */
enum {
  AIR_CIR_PHI_I8=AIR_CIR_CFG_I64+1, AIR_CIR_PHI_I16, AIR_CIR_PHI_I32,
  AIR_CIR_PHI_U8, AIR_CIR_PHI_U16, AIR_CIR_PHI_U32, AIR_CIR_PHI_U64
};

static inline uint8_t air_cir_phi_integer_kind(unsigned bytes, unsigned signed_kind) {
  if(signed_kind>1)return 0;
  switch(bytes) {
  case 1:return signed_kind?AIR_CIR_PHI_I8:AIR_CIR_PHI_U8;
  case 2:return signed_kind?AIR_CIR_PHI_I16:AIR_CIR_PHI_U16;
  case 4:return signed_kind?AIR_CIR_PHI_I32:AIR_CIR_PHI_U32;
  case 8:return signed_kind?AIR_CIR_CFG_I64:AIR_CIR_PHI_U64;
  default:return 0;
  }
}

static inline unsigned air_cir_phi_storage_bytes(unsigned kind) {
  switch(kind) {
  case AIR_CIR_PHI_I8:case AIR_CIR_PHI_U8:return 1;
  case AIR_CIR_PHI_I16:case AIR_CIR_PHI_U16:return 2;
  case AIR_CIR_PHI_I32:case AIR_CIR_PHI_U32:return 4;
  case AIR_CIR_CFG_I64:case AIR_CIR_PHI_U64:return 8;
  default:return 0;
  }
}

/* C23 uses separate signed/unsigned word tags. HolyC instead preserves
 * signedness on its raw operand tag and uses AIR_I64 for integer words. */
static inline AirType air_cir_phi_air_word(unsigned kind) {
  return kind>=AIR_CIR_PHI_U8&&kind<=AIR_CIR_PHI_U64?AIR_U64:AIR_I64;
}

/* Downward frame coordinates refer to the first byte at base - offset.
 * Two byte ranges must not overlap, including exact aliases of different widths. */
static inline int air_cir_phi_frame_disjoint(uint32_t a,unsigned kind_a,
                                             uint32_t b,unsigned kind_b) {
  unsigned na=air_cir_phi_storage_bytes(kind_a), nb=air_cir_phi_storage_bytes(kind_b);
  return na && nb && a>=na && b>=nb && (a-na>=b || b-nb>=a);
}

typedef struct {
  uint32_t value, definition, access;
  uint8_t owner, type;
} AirCirPhiRef;

typedef struct {
  AirCirPhiRef refs[3];  /* predecessor values, then the join result */
  uint32_t home;       /* stable producer-local storage identity */
  uint8_t ready;
} AirCirPhi;

typedef struct {
  unsigned identity;
  AirOp op;
  AirType type;
  uint32_t source;
  uint8_t kind;
} AirCirPhiAccess;

static inline int air_cir_phi_ref_valid(const AirCirCfgDiamond *g, AirCirPhiRef r,
                                         unsigned owner, int result) {
  if (!owner || owner > AIR_CIR_CFG_BLOCKS || r.owner != owner ||
      !r.value || !air_cir_phi_storage_bytes(r.type) ||
      r.definition < g->first[owner-1] || r.access > g->terminal[owner-1])
    return 0;
  return result ? r.definition == r.access && r.access < g->terminal[owner-1]
                : r.definition < r.access;
}

/* Requires a producer proof that 'home' is a private integer object with no
 * load before both writes reach the join and no other reaching writes.
 * There is no modification of caller state on rejection. */
static inline int air_cir_phi_build(AirCirPhi *p, const AirCirCfgDiamond *g,
                                    uint32_t home, AirCirPhiRef a, AirCirPhiRef b,
                                    AirCirPhiRef out) {
  if (!p || p->ready || !home || a.type!=out.type || b.type!=out.type || g->finished != 1 || g->entry != 1 ||
      g->join < 2 || g->join > AIR_CIR_CFG_BLOCKS ||
      a.owner == b.owner || a.value == b.value || a.value == out.value ||
      b.value == out.value || a.access == b.access || a.access == out.access ||
      b.access == out.access) return 0;
  if (a.owner != g->yes[0]) { AirCirPhiRef t=a; a=b; b=t; }
  if (!air_cir_phi_ref_valid(g,a,g->yes[0],0) ||
      !air_cir_phi_ref_valid(g,b,g->no[0],0) ||
      !air_cir_phi_ref_valid(g,out,g->join,1) ||
      g->op[a.owner-1] != AIR_CIR_CFG_JUMP || g->yes[a.owner-1] != out.owner ||
      g->op[b.owner-1] != AIR_CIR_CFG_JUMP || g->yes[b.owner-1] != out.owner ||
      g->op[out.owner-1] != AIR_CIR_CFG_RETURN) return 0;
  *p = (AirCirPhi){.refs={a,b,out}, .home=home, .ready=1};
  return 1;
}

/* Resolve the exact copied site and source value at the lowering boundary.
 * IDs 1/2 label the true/false incoming values in this producer's graph;
 * ID 3 is the result. Consumers bind the recipe to a function-local var. */
static inline int air_cir_phi_access(const AirCirPhi *p, unsigned owner,
                                     uint32_t home, uint32_t access,
                                     uint32_t source, AirCirPhiAccess *out) {
  if (!p || !out || p->ready != 1 || p->home != home || !home ||
      !owner || owner > AIR_CIR_CFG_BLOCKS || !access || !source) return 0;
  for (unsigned i=0;i<3;i++) {
    AirCirPhiRef r=p->refs[i];
    if (r.owner!=owner || r.type!=p->refs[2].type || !air_cir_phi_storage_bytes(r.type) ||
        r.access!=access || r.value!=source) continue;
    *out=(AirCirPhiAccess){i+1, i==2?AIR_VGET:AIR_VSET, air_cir_phi_air_word(r.type), source, r.type};
    return 1;
  }
  return 0;
}

/* A bounded, owned partition of the values live across that diamond. Home
 * identities and access sites are unique, but inputs may share a definition.
 * This is still a private integer representation, not whole-function SSA. */
enum { AIR_CIR_PHI_MAX_HOMES = 4, AIR_CIR_PHI_EXTRA_READS = 3 };
typedef struct {
  uint32_t home;
  AirCirPhiRef in[2], result, more[AIR_CIR_PHI_EXTRA_READS];
  uint8_t nmore;
} AirCirPhiInput;

typedef struct {
  uint32_t value, access;
} AirCirPhiRead;

typedef struct {
  AirCirPhi phi[AIR_CIR_PHI_MAX_HOMES];
  AirCirPhiRead more[AIR_CIR_PHI_MAX_HOMES][AIR_CIR_PHI_EXTRA_READS];
  uint8_t count, nmore[AIR_CIR_PHI_MAX_HOMES];
} AirCirPhiGroup;

/* A producer assigns source identity to each read; the first read names
 * the phi result. Later reads use that same result, not additional phis. */
static inline int air_cir_phi_input_read(AirCirPhiInput *i, AirCirPhiRef read) {
  if (!i || !i->home || !read.value || !read.access || read.definition!=read.access ||
      !air_cir_phi_storage_bytes(read.type) || !read.owner || read.owner>AIR_CIR_CFG_BLOCKS ||
      i->nmore>AIR_CIR_PHI_EXTRA_READS) return 0;
  if (!i->result.value) {
    if (i->nmore) return 0;
    i->result=read;
    return 1;
  }
  AirCirPhiRef prev=i->nmore?i->more[i->nmore-1]:i->result;
  if (i->nmore==AIR_CIR_PHI_EXTRA_READS || read.owner!=prev.owner || read.type!=prev.type ||
      read.access<=prev.access)
    return 0;
  i->more[i->nmore++]=read;
  return 1;
}

static inline int air_cir_phi_group_build(AirCirPhiGroup *p, const AirCirCfgDiamond *g,
                                          const AirCirPhiInput *in, unsigned n) {
  if (!p || p->count || !g || !in || !n || n > AIR_CIR_PHI_MAX_HOMES) return 0;
  AirCirPhiGroup group = {0};
  AirCirPhiRead reads[AIR_CIR_PHI_MAX_HOMES*(1+AIR_CIR_PHI_EXTRA_READS)];
  unsigned nread=0;
  for (unsigned i=0;i<n;i++) {
    if (in[i].nmore>AIR_CIR_PHI_EXTRA_READS ||
        !air_cir_phi_build(&group.phi[i],g,in[i].home,in[i].in[0],in[i].in[1],in[i].result))
      return 0;
    for (unsigned j=0;j<i;j++) {
      if (group.phi[j].home == in[i].home) return 0;
      for (unsigned k=0;k<2;k++)
        if (group.phi[j].refs[k].access == group.phi[i].refs[k].access) return 0;
    }
    for (unsigned u=0;u<=in[i].nmore;u++) {
      AirCirPhiRef r=u?in[i].more[u-1]:in[i].result;
      if (u && (!air_cir_phi_ref_valid(g,r,g->join,1) || r.type!=in[i].result.type ||
                r.access<=reads[nread-1].access))
        return 0;
      for (unsigned j=0;j<nread;j++)
        if (reads[j].value==r.value || reads[j].access==r.access) return 0;
      for (unsigned j=0;j<n;j++)
        if (in[j].in[0].value==r.value || in[j].in[1].value==r.value) return 0;
      reads[nread++]=(AirCirPhiRead){r.value,r.access};
      if (u) group.more[i][u-1]=reads[nread-1];
    }
    group.nmore[i]=in[i].nmore;
  }
  group.count=(uint8_t)n;
  *p=group;
  return 1;
}

static inline int air_cir_phi_group_access(const AirCirPhiGroup *p, unsigned owner,
                                           uint32_t home, uint32_t access,
                                           uint32_t source, unsigned *slot,
                                           AirCirPhiAccess *out) {
  if (!p || !slot || !out || !home || !access || !source || !owner ||
      owner>AIR_CIR_CFG_BLOCKS || p->count>AIR_CIR_PHI_MAX_HOMES) return 0;
  for (unsigned i=0;i<p->count;i++) {
    const AirCirPhi *row=&p->phi[i];
    if (row->ready!=1 || home!=row->home) continue;
    if (p->nmore[i]>AIR_CIR_PHI_EXTRA_READS || !air_cir_phi_storage_bytes(row->refs[2].type))
      return 0;
    if (air_cir_phi_access(row,owner,home,access,source,out)) {
      *slot=i;
      return 1;
    }
    if (owner!=row->refs[2].owner) return 0;
    for (unsigned u=0;u<p->nmore[i];u++) {
      const AirCirPhiRead *read=&p->more[i][u];
      if (read->access!=access || read->value!=source) continue;
      *slot=i;
      *out=(AirCirPhiAccess){3,AIR_VGET,air_cir_phi_air_word(row->refs[2].type),source,row->refs[2].type};
      return 1;
    }
    return 0;
  }
  return 0;
}
