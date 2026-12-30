/* Bounded local-struct / small-array Scalar Replacement of Aggregates (SROA)
 * on typed CIR, run right before scoped_mem2reg + AIR lowering.
 *
 * Splits non-escaping entry CIR_LOCALs (4..128 bytes) with disjoint typed
 * accesses into scalar homes for scoped_mem2reg. Incoming copies may
 * initialize the whole object. A single whole-object copy out is allowed for
 * fully defined small float records and opt-in pairs of integer words. */

static inline void cir_sroa_set_scope(CirFn *fn, CirId id, uint32_t sc) {
  if (!fn || !fn->local_scope || !id || sc > fn->nscopes) return;
  if (id >= fn->local_scope_cap) {
    uint32_t ncap = fn->local_scope_cap ? fn->local_scope_cap : 32u;
    while (ncap <= id) {
      if (ncap > UINT32_MAX / 2u) return;
      ncap *= 2u;
    }
    uint32_t *p = (uint32_t *)realloc(fn->local_scope, (size_t)ncap * sizeof *p);
    if (!p) return;
    memset(p + fn->local_scope_cap, 0, (size_t)(ncap - fn->local_scope_cap) * sizeof *p);
    fn->local_scope = p;
    fn->local_scope_cap = ncap;
  }
  fn->local_scope[id] = sc;
}

enum {
  CIR_SROA_MAX_CANDS = 128,
  CIR_SROA_MAX_SLICES = 32,
  CIR_SROA_MAX_BYTES = 128,
  /* A negative root never denotes a candidate. Keep ordinary external
   * pointer operands distinct from aggregate parameter and result homes. */
  CIR_SROA_EXTERNAL_PTR = -2,
};

typedef struct {
  int64_t off;
  unsigned size;
  CirType ty;
  CirId new_local;
} CirSroaSlice;

typedef struct {
  CirId local_id;
  unsigned local_size;
  SrcLoc loc;
  CirType ptr_ty;
  bool disqualified;
  unsigned nslices;
  unsigned ncopies;
  bool copy_out, plain_record, word_record, word_only;
  uint8_t word_copies; /* exact aligned subobject copy-outs, not raw snapshots */
  uint8_t full_copies; /* bounded fully covered private representations */
  uint32_t zero4, zero8; /* one bit per aligned store offset, in 4-byte units */
  unsigned accesses;
  const CirBlock *snapshot_block;
  size_t snapshot_at;
  CirId words[3];
  unsigned replaced;
  CirSroaSlice slices[CIR_SROA_MAX_SLICES];
} CirSroaCand;

static bool cir_sroa_const_int(const CirInst *i, const uint64_t *cval,
                               const uint8_t *chas, uint64_t *out) {
  if (i->type.kind != CIR_INT || !i->type.bits || i->type.bits > 64) return false;
  unsigned bits = i->type.bits;
  uint64_t mask = bits == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << bits) - 1u);
  uint64_t v = 0;
  if (i->op == CIR_CONST) {
    v = i->imm & mask;
  } else if (i->op == CIR_CAST) {
    if (!i->a || !chas[i->a]) return false;
    /* A conversion to _Bool tests truth, even in a constant array index. */
    if (i->type.flags & CIR_BOOL) {
      *out = cval[i->a] != 0;
      return true;
    }
    v = cval[i->a] & mask;
  } else if (i->op == CIR_ADD || i->op == CIR_SUB || i->op == CIR_MUL) {
    if (!i->a || !i->b || !chas[i->a] || !chas[i->b]) return false;
    uint64_t a = cval[i->a], b = cval[i->b];
    if (i->op == CIR_ADD) v = (a + b) & mask;
    else if (i->op == CIR_SUB) v = (a - b) & mask;
    else v = (a * b) & mask;
  } else {
    return false;
  }
  if (!(i->type.flags & CIR_UNSIGNED) && bits < 64 &&
      (v & (UINT64_C(1) << (bits - 1u))))
    v |= ~mask;
  *out = v;
  return true;
}

static bool cir_sroa_scalar_ok(CirType t, unsigned *bytes_out) {
  if (t.abi || (t.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))) return false;
  if (t.kind == CIR_INT && (t.bits == 8 || t.bits == 16 || t.bits == 32 || t.bits == 64) &&
      t.size == t.bits / 8u) {
    *bytes_out = t.size;
    return true;
  }
  if (t.kind == CIR_FLOAT && (t.bits == 32 || t.bits == 64) &&
      t.size == t.bits / 8u) {
    *bytes_out = t.size;
    return true;
  }
  if (t.kind == CIR_PTR && (t.size == 4 || t.size == 8)) {
    *bytes_out = t.size;
    return true;
  }
  return false;
}

static void cir_sroa_record_access(CirSroaCand *c, int64_t off, CirType ty) {
  if (c->disqualified) return;
  unsigned sz = 0;
  if (!cir_sroa_scalar_ok(ty, &sz) || off < 0 ||
      (uint64_t)off + sz > c->local_size) {
    c->disqualified = true;
    return;
  }
  for (unsigned s = 0; s < c->nslices; s++) {
    CirSroaSlice *sl = &c->slices[s];
    if (sl->off == off && sl->size == sz) {
      /* Same bytes must keep identical scalar representation (no punning). */
      if (sl->ty.kind != ty.kind || sl->ty.bits != ty.bits ||
          (sl->ty.flags & (CIR_UNSIGNED | CIR_BOOL)) !=
          (ty.flags & (CIR_UNSIGNED | CIR_BOOL)))
        c->disqualified = true;
      return;
    }
    if (off < sl->off + (int64_t)sl->size && sl->off < off + (int64_t)sz) {
      c->disqualified = true; /* partial overlap */
      return;
    }
  }
  if (c->nslices >= CIR_SROA_MAX_SLICES) {
    c->disqualified = true;
    return;
  }
  c->slices[c->nslices++] = (CirSroaSlice){off, sz, ty, 0};
}

static void cir_sroa_disqualify_if(CirId op, const int16_t *root_cand,
                                   CirId max_id, CirSroaCand *cands) {
  if (op && op < max_id && root_cand[op] >= 0)
    cands[root_cand[op]].disqualified = true;
}

static bool cir_sroa_zero_store(const CirInst *i, int64_t off, unsigned local_size,
                                CirId max_id, const uint8_t *chas, const uint64_t *cval) {
  return i->op == CIR_STORE && i->type.kind == CIR_INT &&
         !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
         (i->type.size == 4 || i->type.size == 8) &&
         i->b && i->b < max_id && chas[i->b] && cval[i->b] == 0 &&
         off >= 0 && (uint64_t)off + i->type.size <= local_size &&
         (off % (int64_t)i->type.size) == 0;
}

/* A whole copy out observes every byte. Require disjoint slices covering
 * the local (no padding or punning): the legacy two-word/float cases or
 * fully covered plain integer partitions in the scoped SSA path.
 * For each slice follow only paths on which it is still undefined; a full
 * store or admitted incoming copy ends that path. */
static bool cir_sroa_copy_out_ok(const CirFn *fn, const CirSroaCand *c, int root,
                                 const int16_t *root_cand, const int64_t *ptr_off,
                                 CirId max_id, const uint8_t *chas, const uint64_t *cval,
                                 bool allow_int_pair) {
  enum { MAX_BLOCKS = 256 };
  if (!c->nslices || c->nslices > 4 || fn->len > MAX_BLOCKS ||
      (c->full_copies ? (c->copy_out || c->word_copies) :
       c->word_copies ? (c->copy_out || c->ncopies>1) : c->ncopies)) return false;
  unsigned covered = 0;
  bool all_float = true;
  for (unsigned s = 0; s < c->nslices; s++) {
    const CirSroaSlice *sl = &c->slices[s];
    covered += sl->size;
    if (sl->ty.kind != CIR_FLOAT || (sl->size != 4 && sl->size != 8))
      all_float = false;
  }
  if (!c->word_copies && covered != c->local_size) return false;
  if (c->full_copies) {
    /* Only plain, fully partitioned integer representations. Narrow loads
       and stores retain the original value and exact object width. Preserve
       the legacy single two-word integer/pointer case as a subset. */
    bool legacy_pair = c->full_copies == 1 && !c->ncopies && c->nslices == 2;
    for (unsigned s = 0; s < c->nslices; s++) {
      const CirSroaSlice *sl = &c->slices[s];
      /* More than four scalar moves or sub-word normalization can cost
         more than the packed original copy; leave those partitions intact. */
      bool integer = sl->ty.kind == CIR_INT && sl->size >= 4 &&
                     !(sl->ty.flags & ~CIR_UNSIGNED);
      if (!integer && !(legacy_pair && sl->size == 8 &&
                        forwarded_type(sl->ty) && sl->ty.kind == CIR_PTR))
        return false;
    }
  } else if (!c->word_copies && !all_float) {
    if (!allow_int_pair || c->nslices != 2) return false;
    for (unsigned s = 0; s < 2; s++) {
      const CirSroaSlice *sl = &c->slices[s];
      if (sl->size != 8 || !forwarded_type(sl->ty) || sl->ty.kind == CIR_FLOAT)
        return false;
    }
  }
  /* Bundle the previous per-slice undefined-path walks. A bit enters a
   * block at most once; coalesced bits share its instruction/CFG scan.
   * This is the union of possible uninitialized states, not a value phi. */
  uint8_t seen[MAX_BLOCKS+1]={0}, todo[MAX_BLOCKS+1]={0};
  unsigned pending[MAX_BLOCKS]={1},n=1;
  seen[1]=todo[1]=(1u<<c->nslices)-1u;
  while(n){
    const unsigned b=pending[--n];
    uint8_t unset=todo[b];todo[b]=0;
    const CirBlock *bb=&fn->blocks[b-1];
    for(size_t k=0;unset&&k<bb->len;k++){
      const CirInst *i=&bb->inst[k];
      if(i->op==CIR_COPY){
        if(root_cand[i->b]==root){
          if(!c->word_copies)return false;
          for(unsigned s=0;s<c->nslices;s++)
            if((unset&(1u<<s))&&ptr_off[i->b]==c->slices[s].off)return false;
        }
        if((c->word_copies||c->full_copies)&&root_cand[i->a]==root)unset=0;
      }else if((i->op==CIR_LOAD||i->op==CIR_STORE)&&root_cand[i->a]==root){
        int64_t off=ptr_off[i->a];
        bool zero=cir_sroa_zero_store(i,off,c->local_size,max_id,chas,cval);
        for(unsigned s=0;s<c->nslices;s++){
          unsigned bit=1u<<s;
          if(!(unset&bit))continue;
          const CirSroaSlice *sl=&c->slices[s];
          if((off==sl->off&&i->type.size==sl->size)||
             (zero&&off<=sl->off&&sl->off+sl->size<=off+i->type.size)){
            if(i->op==CIR_LOAD)return false;
            unset&=~bit;
          }
        }
      }
    }
    if(!unset)continue;
    unsigned succ[2],count=cir_block_succs(fn,b,succ,2);
    if(count>2)return false;
    for(unsigned j=0;j<count;j++){
      unsigned next=succ[j];
      if(!next||next>fn->len)return false;
      uint8_t more=unset&~seen[next];
      if(more){
        if(!todo[next])pending[n++]=next;
        seen[next]|=more;todo[next]|=more;
      }
    }
  }
  return true;
}

/* Use unsigned words as object representations, including any padding.
 * The typed 24-byte case avoids two overlapping vector transfers per copy.
 * The single-word case is a scalar staged for an unaligned byte copy. */
static bool cir_sroa_snapshot_type(CirType t) {
  return t.kind == CIR_AGG && !t.abi &&
      ((t.size == 24 && t.align == 8 && t.flags == CIR_BY_MEMORY) ||
       (t.size == 8 && t.align == 1 && !t.flags));
}

/* Bound the live range to a short straight-line sequence. Account for
 * every scalar access and copy counted by the whole-function escape scan.
 * A snapshot may cross one ordinary assignment (a swap), never a call.
 * Partial updates must replace an entire aligned unsigned word. */
static bool cir_sroa_snapshot_ok(CirSroaCand *c, int root,
                                const int16_t *root_cand, const int64_t *ptr_off) {
  bool single = c->local_size == 8;
  if (single ? (c->ncopies || c->accesses != 1) :
               (!c->plain_record || c->ncopies != 1 || c->accesses > 3)) return false;
  unsigned remaining = c->accesses;
  bool crossed_copy = false;
  for (size_t k = c->snapshot_at; k && c->snapshot_at - k < 16;) {
    const CirInst *i = &c->snapshot_block->inst[--k];
    switch (i->op) {
    case CIR_STORE:
      if (root_cand[i->a] != root || !remaining || i->type.kind != CIR_INT ||
          i->type.flags != CIR_UNSIGNED || i->type.bits != 64 || i->type.size != 8 ||
          ptr_off[i->a] % 8) return false;
      if (single) return true;
      c->replaced |= 1u << (ptr_off[i->a] / 8);
      remaining--;
      break;
    case CIR_COPY:
      if (single || !cir_sroa_snapshot_type(i->type) || i->type.size != 24 ||
          root_cand[i->b] != CIR_SROA_EXTERNAL_PTR) return false;
      if (root_cand[i->a] == root) return !remaining;
      if (crossed_copy || root_cand[i->a] != CIR_SROA_EXTERNAL_PTR) return false;
      crossed_copy = true;
      break;
    case CIR_LOAD:
      if (root_cand[i->a] == root || !forwarded_type(i->type)) return false;
      break;
    case CIR_CONST: case CIR_CAST: case CIR_PTRADD: case CIR_ADD: case CIR_SUB:
    case CIR_MUL: case CIR_SYMBOL:
      break;
    default: return false;
    }
  }
  return false;
}

static int cir_sroa_copy_root(const CirInst *i, const int16_t *root_cand,
                              const CirSroaCand *cands) {
  int dc = root_cand[i->a], sc = root_cand[i->b];
  if (dc >= 0 && !cands[dc].disqualified) return dc;
  if (sc >= 0 && !cands[sc].disqualified) return sc;
  return -1;
}

static bool cir_sroa_reserve(CirBlock *bb, size_t extra) {
  size_t need = bb->len + extra;
  if (need < bb->len) return false;
  if (need > bb->cap) {
    size_t ncap = bb->cap ? bb->cap : 16;
    while (ncap < need) {
      if (ncap > SIZE_MAX / 2) return false;
      ncap *= 2;
    }
    if (ncap > SIZE_MAX / sizeof *bb->inst) return false;
    CirInst *p = realloc(bb->inst, ncap * sizeof *bb->inst);
    if (!p) return false;
    bb->inst = p;
    bb->cap = ncap;
  }
  return true;
}

/* Native register SIMD consumes aggregate addresses directly. Split records
 * of uniform vectors into full-width locals before scalar SROA, so each
 * field can use the existing vector slot and SSA machinery. Only COPY can
 * span fields. Its other end cannot alias a private record: every derived
 * address is accounted for below, including inlined return casts. */
static bool cir_sroa_vectors(CirFn *fn, CirSroaCand *cands, unsigned ncands,
                             const int16_t *root, const int64_t *off, unsigned width,
                             const uint8_t *chas, const uint64_t *cval) {
  typedef struct {
    unsigned count, pending;
    size_t block;
    bool used;
    CirId field[CIR_SROA_MAX_BYTES / 16];
  } Record;
  Record rec[CIR_SROA_MAX_CANDS] = {0};
  unsigned possible = 0;
  for (unsigned c = 0; c < ncands; c++) {
    unsigned size = cands[c].local_size;
    if (!cands[c].word_only && size > width && !(size % width)) {
      rec[c].count = size / width;
      possible++;
    }
  }
  if (!possible) return false;
  for (size_t h = 0; h < fn->ninline_homes; h++) {
    int c = root[fn->inline_homes[h]];
    if (c >= 0) rec[c].count = 0;
  }
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = &fn->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      for (size_t n = 0; n < cir_nargs(i); n++) {
        int c = root[cir_arg(i, n)];
        if (c >= 0) rec[c].count = 0;
      }
      /* Read the source before considering any destination overwrite. */
      for (int side = 1; side >= 0; --side) {
        CirId id = side ? i->b : i->a;
        int c = root[id];
        if (c < 0 || !rec[c].count) continue;
        Record *r = rec + c;
        if (!side && (i->op == CIR_PTRADD || i->op == CIR_CAST) &&
            i->id && root[i->id] == c) continue;
        if (r->pending && r->block != b) { r->count = 0; continue; }
        /* A partial initializer may be discarded only when a complete
         * write kills it in this block before any observation. */
        if (!side && cir_sroa_zero_store(i, off[id], cands[c].local_size,
                                         fn->next_id, chas, cval)) {
          r->pending |= 1u << (off[id] / width);
          r->block = b;
          continue;
        }
        unsigned bytes = i->type.size;
        bool copy = i->op == CIR_COPY && root[i->a] != root[i->b];
        if ((!copy && i->op != CIR_VECTOR_LANE && i->op != CIR_VECTOR_BLENDV) ||
            i->type.kind != CIR_AGG || (i->type.flags & (CIR_VOLATILE|CIR_ATOMIC|CIR_SEG_MASK)) ||
            (bytes != width && !(copy && bytes == cands[c].local_size)) ||
            off[id] < 0 || off[id] % width || (uint64_t)off[id] + bytes > cands[c].local_size) {
          r->count = 0;
          continue;
        }
        r->used |= bytes == width;
        unsigned mask = ((1u << (bytes / width)) - 1) << (off[id] / width);
        if (copy && !side) r->pending &= ~mask;
        else if (r->pending & mask) r->count = 0;
      }
    }
  }
  unsigned fields = 0;
  for (unsigned c = 0; c < ncands; c++) {
    if (!rec[c].used || rec[c].pending) rec[c].count = 0;
    fields += rec[c].count;
  }
  if (!fields) return false;
  size_t *growth = calloc(fn->len, sizeof *growth);
  if (!growth) return false;
  growth[0] = fields;
  for (size_t b = 0; b < fn->len; b++) {
    CirBlock *bb = &fn->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_COPY && i->type.size > width &&
          ((root[i->a] >= 0 && rec[root[i->a]].count) ||
           (root[i->b] >= 0 && rec[root[i->b]].count)))
        growth[b] += 3 * (i->type.size / width);
    }
    if (!cir_sroa_reserve(bb, growth[b])) { free(growth); return false; }
  }
  for (size_t b = 0; b < fn->len; b++) {
    CirBlock *bb = &fn->blocks[b];
    size_t out = 0;
    if (growth[b]) memmove(bb->inst + growth[b], bb->inst, bb->len * sizeof *bb->inst);
    if (!b) for (unsigned c = 0; c < ncands; c++) {
      uint32_t csc = (fn->local_scope && cands[c].local_id < fn->local_scope_cap)
                         ? fn->local_scope[cands[c].local_id] : 0u;
      for (unsigned j = 0; j < rec[c].count; j++) {
        rec[c].field[j] = fn->next_id++;
        bb->inst[out++] = (CirInst){.op=CIR_LOCAL, .type=cands[c].ptr_ty,
            .id=rec[c].field[j], .imm=width, .hi=width, .loc=cands[c].loc};
        if (csc) cir_sroa_set_scope(fn, rec[c].field[j], csc);
      }
    }
    for (size_t k = 0; k < bb->len; k++) {
      CirInst i = bb->inst[growth[b] + k];
      if (root[i.id] >= 0 && rec[root[i.id]].count) continue;
      int dc = root[i.a], sc = root[i.b];
      bool dst = dc >= 0 && rec[dc].count, src = sc >= 0 && rec[sc].count;
      if (!dst && !src) { bb->inst[out++] = i; continue; }
      if (i.op == CIR_STORE) continue;
      unsigned count = i.type.size / width;
      if (count > 1) i.type = (CirType){.kind=CIR_AGG, .size=width, .align=1};
      for (unsigned j = 0; j < count; j++) {
        CirInst part = i;
        if (dst) part.a = rec[dc].field[off[i.a] / width + j];
        if (src) part.b = rec[sc].field[off[i.b] / width + j];
        if (j && (!dst || !src)) {
          CirId delta = fn->next_id++, ptr = fn->next_id++;
          bb->inst[out++] = (CirInst){.op=CIR_CONST, .id=delta, .imm=j*width, .loc=i.loc,
              .type={.kind=CIR_INT, .bits=64, .size=8, .align=8, .flags=CIR_UNSIGNED}};
          bb->inst[out++] = (CirInst){.op=CIR_PTRADD, .id=ptr, .type=cands[dst ? dc : sc].ptr_ty,
              .a=dst ? i.b : i.a, .b=delta, .loc=i.loc};
          if (dst) part.b = ptr;
          else part.a = ptr;
        }
        bb->inst[out++] = part;
      }
    }
    bb->len = out;
  }
  free(growth);
  return true;
}

/* Initializing a nested record can clear its storage once for the parent
 * and again for each child. Track zeroed four-byte units for one object
 * within a straight-line run. Any potential observation or other write
 * ends the run. The stores have no results and all address computations
 * remain available to subsequent users. */
static bool cir_sroa_duplicate_zeros(CirFn *fn, const CirSroaCand *cands,
                                     const int16_t *root, const int64_t *off,
                                     const uint8_t *chas, const uint64_t *cval) {
  bool changed = false;
  for (size_t b = 0; b < fn->len; b++) {
    CirBlock *bb = fn->blocks + b;
    int prev = -1;
    uint32_t zero = 0;
    size_t out = 0;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = bb->inst + k;
      if (i->op == CIR_STORE && !i->id && root[i->a] >= 0 && !cands[root[i->a]].word_only &&
          cir_sroa_zero_store(i, off[i->a], cands[root[i->a]].local_size,
                              fn->next_id, chas, cval)) {
        int c = root[i->a];
        if (prev != c) { prev = c; zero = 0; }
        uint32_t mask = (i->type.size == 8 ? 3u : 1u) << (off[i->a] / 4);
        if ((mask & zero) == mask) { changed = true; continue; }
        zero |= mask;
      } else if (i->op != CIR_CONST && i->op != CIR_PTRADD) prev = -1;
      if (out != k) bb->inst[out] = *i;
      out++;
    }
    bb->len = out;
  }
  return changed;
}

static bool cir_sroa_function_mode(CirFn *fn,bool label_policy,bool copy_out,bool snapshot,
                              bool ssa_copy_out,
                              unsigned *locals_split_out,
                              unsigned *slices_created_out, bool *retry) {
  if (!fn || !fn->len || fn->ms_abi ||
      (label_policy&&(fn->preserve_none||fn->has_musttail)) || fn->gnu_setjmp || fn->variadic ||
      fn->has_alloca || fn->noipa || fn->next_id <= 1 || fn->next_id > 262144)
    return false;
  bool float_copy_out = true;
  unsigned vector_width = 0;
  /* True indirect entries do not change the identity of disjoint fields in
     a private entry allocation. In explicit native dispatcher mode admit
     only the basic storage split, never copy-in/out/snapshot/zero-dedup
     reasoning across these edges. A scanner cannot move a label anchor. */
  unsigned jumps=0,marks=0;
  bool label_addr=false,unsafe=false;
  for(size_t b=0;b<fn->len;b++){
    const CirBlock *bb=&fn->blocks[b];
    for(size_t k=0;k<bb->len;k++){
      const CirInst *i=&bb->inst[k];CirOp op=i->op;
      if(label_policy&&op==CIR_CALL&&(i->call_flags&(CIR_CALL_PRESERVE_NONE|CIR_CALL_MUSTTAIL)))return false;
      if(op==CIR_VECTOR_LANE&&i->type.size>vector_width)vector_width=i->type.size;
      if((op==CIR_FRAME_ADDRESS&&cir_frame_address_escapes(fn))||op==CIR_RETURN_ADDRESS||cir_returns_twice(i)){
        unsafe=true;float_copy_out=copy_out=snapshot=false;
      }
      if(op==CIR_ASM||op==CIR_ALLOCA||op==CIR_VLA_ALLOC||op==CIR_GNU_SETJMP)return false;
      if(!label_policy&&(op==CIR_INDIRECT_JUMP||op==CIR_LABEL_ADDR))return false;
      if(op==CIR_INDIRECT_JUMP)++jumps;
      if(op==CIR_LABEL_ADDR){label_addr=true;if(!i->yes||i->yes>fn->len)unsafe=true;}
      if(op==CIR_LABEL_MARK){++marks;if(k||!b)unsafe=true;}
      if(op==CIR_STACK_SAVE||op==CIR_STACK_RESTORE||op==CIR_GNU_LONGJMP||op==CIR_X64_PAUSE)unsafe=true;
    }
  }
  bool indirect=jumps||label_addr;
  if(indirect){
    if(!label_policy||fn->len<64||fn->len>8192||jumps<4||marks<16||unsafe)return false;
    float_copy_out=copy_out=snapshot=false;
  }

  CirId max_id = fn->next_id;
  /* Collect entry-block CIR_LOCAL candidates (4..128 bytes).
   * Quick pre-scan avoids allocating the candidate array when none exist. */
  const CirBlock *entry = &fn->blocks[0];
  bool any_cand = false;
  for (size_t k = 0; k < entry->len && !any_cand; k++) {
    const CirInst *i = &entry->inst[k];
    if (i->op == CIR_LOCAL && i->id && i->id < max_id &&
        !(i->subop & CIR_LOCAL_SCALAR) && i->imm >= 4 && i->imm <= CIR_SROA_MAX_BYTES)
      any_cand = true;
  }
  if (!any_cand) return false;
  CirSroaCand *cands = calloc(CIR_SROA_MAX_CANDS, sizeof *cands);
  if (!cands) return false;
  unsigned ncands = 0;
  /* The SIMD splitter is attempted first. Newly emitted width-sized fields
   * are not compound records and must not consume this bounded window ahead
   * of more records in a large inlined loop. */
  int has_packed = vector_width == 16 || vector_width == 32;
  int prior_passes=has_packed ? 2 : 1;
  for (int p = 0; p < prior_passes + (ssa_copy_out && copy_out); ++p) {
    for (size_t k = 0; k < entry->len && ncands < CIR_SROA_MAX_CANDS; k++) {
      const CirInst *i = &entry->inst[k];
      if (i->op != CIR_LOCAL || !i->id || i->id >= max_id) continue;
      if (i->subop & CIR_LOCAL_SCALAR) continue;
      bool taken=(i->subop&CIR_LOCAL_ADDR_TAKEN)!=0;
      bool word_record=(i->subop&CIR_LOCAL_PLAIN_WORD_RECORD)!=0;
      /* An AST address expression is needed for memcpy, but cannot by
       * itself prove an actual escape. Consider these separately, only for
       * the exact word-copy path, after ordinary candidates. */
      if (p==prior_passes ? (!taken || !word_record) : taken) continue;
      if (i->imm < 4 || i->imm > CIR_SROA_MAX_BYTES) continue;
      bool compound = has_packed && i->imm > vector_width && !(i->imm % vector_width);
      if (p<prior_passes && has_packed && compound != (p == 0)) continue;
      cands[ncands++] = (CirSroaCand){
          .local_id = i->id,
          .plain_record = (i->subop & CIR_LOCAL_PLAIN_RECORD) != 0,
          .word_record=word_record,.word_only=taken,
          .local_size = (unsigned)i->imm,
          .loc = i->loc,
          .ptr_ty = i->type,
      };
    }
  }
  if (!ncands) { free(cands); return false; }

  int16_t *root_cand = malloc((size_t)max_id * sizeof *root_cand);
  int64_t *ptr_off = calloc((size_t)max_id, sizeof *ptr_off);
  uint64_t *cval = calloc((size_t)max_id, sizeof *cval);
  uint8_t *chas = calloc((size_t)max_id, 1);
  if (!root_cand || !ptr_off || !cval || !chas) {
    free(cands); free(root_cand); free(ptr_off); free(cval); free(chas);
    return false;
  }
  for (CirId id = 0; id < max_id; id++) root_cand[id] = -1;
  for (unsigned c = 0; c < ncands; c++)
    root_cand[cands[c].local_id] = (int16_t)c;

  /* Pass 1: propagate integer constants & derived (cand, const_off) pointers.
   * Run a second sweep if blocks are non-RPO so definitions in earlier blocks
   * that appear later in the array still propagate cleanly. */
  for (unsigned pass = 0; pass < 2; pass++) {
    bool progress = false;
    for (size_t b = 0; b < fn->len; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (!i->id || i->id >= max_id) continue;
        if (!chas[i->id]) {
          uint64_t v = 0;
          if (cir_sroa_const_int(i, cval, chas, &v)) {
            cval[i->id] = v;
            chas[i->id] = 1;
            progress = true;
          }
        }
        if (root_cand[i->id] < 0) {
          if (snapshot && i->type.kind == CIR_PTR)
            root_cand[i->id] = CIR_SROA_EXTERNAL_PTR;
          if (i->op == CIR_PTRADD && i->a && i->a < max_id &&
              root_cand[i->a] >= 0 && i->b && i->b < max_id && chas[i->b]) {
            int64_t delta = (int64_t)cval[i->b];
            int64_t base = ptr_off[i->a];
            if (!((delta > 0 && base > INT64_MAX - delta) ||
                  (delta < 0 && base < INT64_MIN - delta))) {
              root_cand[i->id] = root_cand[i->a];
              ptr_off[i->id] = base + delta;
              progress = true;
            }
          } else if (i->op == CIR_CAST &&
                     (i->type.kind == CIR_PTR || i->type.kind == CIR_AGG) &&
                     i->a && i->a < max_id && root_cand[i->a] >= 0) {
            root_cand[i->id] = root_cand[i->a];
            ptr_off[i->id] = ptr_off[i->a];
            progress = true;
          }
        }
      }
    }
    if (!progress) break;
  }

  if ((vector_width == 16 || vector_width == 32) && float_copy_out &&
      cir_sroa_vectors(fn, cands, ncands, root_cand, ptr_off, vector_width, chas, cval)) {
    free(cands); free(root_cand); free(ptr_off); free(cval); free(chas);
    *retry = true;
    return true;
  }

  bool dedup = float_copy_out &&
      cir_sroa_duplicate_zeros(fn, cands, root_cand, ptr_off, chas, cval);
  /* Pass 2: check every use of every candidate & derived pointer. */
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = &fn->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOAD || i->op == CIR_STORE) {
        /* Storing a derived pointer as data escapes it. */
        if (i->op == CIR_STORE) cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
        if (i->a && i->a < max_id && root_cand[i->a] >= 0) {
          CirSroaCand *c = &cands[root_cand[i->a]];
          c->accesses++;
          if (cir_sroa_zero_store(i, ptr_off[i->a], c->local_size, max_id, chas, cval)) {
            uint32_t bit = UINT32_C(1) << (ptr_off[i->a] / 4);
            if (i->type.size == 4) c->zero4 |= bit;
            else c->zero8 |= bit;
          } else {
            cir_sroa_record_access(c, ptr_off[i->a], i->type);
          }
        }
        continue;
      }
      if (i->op == CIR_PTRADD || i->op == CIR_CAST) {
        if (i->op == CIR_PTRADD)
          cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
        if (i->a && i->a < max_id && root_cand[i->a] >= 0 &&
            (!i->id || i->id >= max_id || root_cand[i->id] != root_cand[i->a]))
          cands[root_cand[i->a]].disqualified = true;
        continue;
      }
      if (i->op == CIR_COPY) {
        /* #4 Restricted SROA copy-slicing: allow whole-object copy INTO a
         * non-escaping aggregate candidate (dst = *ext_src) when src is not
         * derived from any SROA candidate and non-volatile/atomic. */
        int16_t dc = (i->a && i->a < max_id) ? root_cand[i->a] : -1;
        int16_t sc = (i->b && i->b < max_id) ? root_cand[i->b] : -1;
        if (!indirect && dc >= 0 && sc < 0 && ptr_off[i->a] == 0 &&
            !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
            i->type.size == cands[dc].local_size && cands[dc].ncopies < 4) {
          cands[dc].ncopies++;
          continue;
        }
        if (snapshot && dc == CIR_SROA_EXTERNAL_PTR && sc >= 0 && !ptr_off[i->b] &&
            !cands[sc].snapshot_block && i->type.size == cands[sc].local_size &&
            cir_sroa_snapshot_type(i->type)) {
          cands[sc].snapshot_block = bb;
          cands[sc].snapshot_at = k;
          continue;
        }
        /* A byte-copy of exactly one private initialized unsigned word
         * can consume an ordinary scalar slice at the original copy site.
         * Keep source staging/whole-record snapshots separate. The other
         * end is not derived from this or another candidate. */
        if (ssa_copy_out && copy_out && sc >= 0 && dc < 0 &&
            cands[sc].word_record && cands[sc].local_size >= 16 &&
            cands[sc].local_size <= 32 && cands[sc].word_copies < 4 &&
            i->type.kind == CIR_AGG && !i->type.flags && !i->type.abi &&
            i->type.size == 8 && i->type.align == 1 && ptr_off[i->b] >= 0 &&
            (uint64_t)ptr_off[i->b] <= cands[sc].local_size - 8 &&
            ptr_off[i->b] % 8 == 0) {
          CirType word={.kind=CIR_INT,.flags=CIR_UNSIGNED,.bits=64,.size=8,.align=8};
          cir_sroa_record_access(&cands[sc],ptr_off[i->b],word);
          ++cands[sc].word_copies;
          continue;
        }
        /* A full private integer partition can flow through repeated copies
         * and copy chains. Process the source first; a later sweep can then
         * split the destination using its newly exposed field definitions. */
        if (ssa_copy_out && copy_out && sc >= 0 && sc != dc &&
            cands[sc].word_record && !cands[sc].word_only &&
            (cands[sc].local_size>=16 ||
             (dc>=0 && cands[dc].word_record && !cands[dc].word_only)) &&
            !cands[sc].copy_out && !cands[sc].word_copies &&
            cands[sc].full_copies < 8 && !ptr_off[i->b] &&
            (dc < 0 || !ptr_off[i->a]) && i->type.kind == CIR_AGG &&
            !(i->type.flags & ~CIR_BY_MEMORY) &&
            (!i->type.abi || i->type.abi == (AIR_ABI_INTEGER | (AIR_ABI_INTEGER << 2))) &&
            i->type.size == cands[sc].local_size &&
            (dc < 0 || i->type.size == cands[dc].local_size)) {
          if (dc >= 0) cands[dc].disqualified = true;
          ++cands[sc].full_copies;
          continue;
        }
        /* Small float-struct copy-out (e.g. inlined b2Vec2/b2Rot/b2AABB return)
         * or opt-in 16-byte integer pair copy-out. If dst is also a candidate,
         * disqualify dst for this pass so src expands first and pass 2 splits dst. */
        bool int_pair_out = sc >= 0 && copy_out && dc < 0 && i->type.kind == CIR_AGG &&
            !i->type.flags && i->type.align == 8 &&
            i->type.abi == (AIR_ABI_INTEGER | (AIR_ABI_INTEGER << 2)) &&
            i->type.size == 16 && cands[sc].local_size == 16;
        bool float_struct_out = float_copy_out && sc >= 0 && i->type.kind == CIR_AGG &&
            !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
            (i->type.size == 8 || i->type.size == 16) &&
            i->type.size == cands[sc].local_size &&
            (i->type.abi == AIR_ABI_SSE ||
             i->type.abi == (AIR_ABI_SSE | (AIR_ABI_SSE << 2)));
        if (sc >= 0 && !ptr_off[i->b] && !cands[sc].copy_out && !cands[sc].full_copies &&
            (int_pair_out || (float_struct_out && sc != dc))) {
          if (dc >= 0) cands[dc].disqualified = true;
          cands[sc].copy_out = true;
          continue;
        }
        cir_sroa_disqualify_if(i->a, root_cand, max_id, cands);
        cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
        continue;
      }
      /* SELECT has a third, explicitly stored condition operand. Even
         pointer truth observes that address; keep it on the ordinary path. */
      if(i->op==CIR_SELECT)cir_sroa_disqualify_if(i->yes,root_cand,max_id,cands);
      /* Any other instruction touching a candidate pointer disqualifies it. */
      cir_sroa_disqualify_if(i->a, root_cand, max_id, cands);
      cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
      /* Includes overflow result pointers and compare-exchange desired values. */
      for (size_t a = 0; a < cir_nargs(i); a++)
        cir_sroa_disqualify_if(cir_arg(i, a), root_cand, max_id, cands);
    }
  }

  /* Admit only candidates with >=2 slices or a single sub-slice smaller than
   * the aggregate, and never touch callback inline_homes metadata. */
  for (size_t h = 0; h < fn->ninline_homes; h++)
    cir_sroa_disqualify_if(fn->inline_homes[h], root_cand, max_id, cands);

  unsigned admitted = 0, total_slices = 0, copies = 0, zero_inits = 0;
  for (unsigned c = 0; c < ncands; c++) {
    CirSroaCand *cd = &cands[c];
    if (cd->snapshot_block) {
      if (cd->disqualified || cd->word_only || cd->copy_out || cd->word_copies || cd->full_copies ||
          !cir_sroa_snapshot_ok(cd, c, root_cand, ptr_off)) {
        cd->disqualified = true;
        continue;
      }
      /* No new homes. Save immutable CIR value IDs at the original writes. */
      cd->nslices = cd->local_size / 8;
      copies += cd->ncopies + 1;
      admitted++;
      continue;
    }
    if (cd->disqualified || (cd->word_only && !cd->word_copies) || cd->nslices == 0 ||
        (cd->nslices == 1 && cd->slices[0].size == cd->local_size) ||
        (cd->ncopies && cd->nslices > 8) ||
        ((cd->copy_out || cd->word_copies || cd->full_copies) && !cir_sroa_copy_out_ok(fn, cd, c, root_cand, ptr_off,
                                               max_id, chas, cval, copy_out))) {
      cd->disqualified = true;
      continue;
    }
    if (cd->zero4 || cd->zero8) {
      /* A store may zero several complete slices, never part of a slice.
       * Check distinct store offsets without rescanning the whole function. */
      for (unsigned size = 4; size <= 8; size += 4) {
        uint32_t mask = size == 4 ? cd->zero4 : cd->zero8;
        for (; mask; mask &= mask - 1) {
          int64_t off = 4 * __builtin_ctz(mask), end = off + size;
          for (unsigned s = 0; s < cd->nslices; s++) {
            int64_t lo = cd->slices[s].off, hi = lo + cd->slices[s].size;
            if (lo < end && off < hi && (lo < off || hi > end))
              cd->disqualified = true;
          }
        }
      }
      if (cd->disqualified) continue;
      zero_inits++;
    }
    /* Keep 16-byte homogeneous f32[4]/f64[2] local vectors intact in
     * single-block functions so air_frame_slp packs them into 128-bit SIMD/FMA. */
    if (fn->len == 1 && cd->local_size == 16 &&
        (cd->nslices == 4 || cd->nslices == 2)) {
      bool all_fp = true;
      unsigned want_sz = 16u / cd->nslices;
      for (unsigned s = 0; s < cd->nslices; s++) {
        if (cd->slices[s].ty.kind != CIR_FLOAT || cd->slices[s].size != want_sz) {
          all_fp = false;
          break;
        }
      }
      if (all_fp) {
        cd->disqualified = true;
        continue;
      }
    }
    copies += cd->ncopies + cd->copy_out + cd->word_copies + cd->full_copies;
    admitted++;
    total_slices += cd->nslices;
  }
  /* Reserve all copy / zero-init expansion space before changing any IDs.
   * A failed allocation must leave even earlier blocks usable as-is. */
  bool need_growth = (copies || zero_inits);
  size_t *growth = need_growth ? calloc(fn->len, sizeof *growth) : NULL;
  if (!admitted || (need_growth && !growth)) goto decline;
  if (need_growth) {
    for (size_t b = 0; b < fn->len; b++) {
      CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_COPY) {
          int root = cir_sroa_copy_root(i, root_cand, cands);
          if (root < 0) continue;
          growth[b] += 4u * cands[root].nslices;
        } else if (i->op == CIR_STORE && i->a && i->a < max_id && root_cand[i->a] >= 0) {
          const CirSroaCand *cd = &cands[root_cand[i->a]];
          if (!cd->disqualified && !cd->snapshot_block && (cd->zero4 || cd->zero8) &&
              cir_sroa_zero_store(i, ptr_off[i->a], cd->local_size, max_id, chas, cval))
            growth[b] += 2u * cd->nslices;
        }
      }
      if (b && growth[b] && !cir_sroa_reserve(bb, growth[b])) goto decline;
    }
  }

  /* Pass 3: prepend scalar CIR_LOCALs at the start of entry block so every
   * access in bb1 and dominated blocks sees the definition first. */
  {
    CirBlock *eb = &fn->blocks[0];
    if (!cir_sroa_reserve(eb, total_slices + (growth ? growth[0] : 0))) goto decline;
    memmove(eb->inst + total_slices, eb->inst, eb->len * sizeof *eb->inst);
    eb->len += total_slices;
    size_t pos = 0;
    for (unsigned c = 0; c < ncands; c++) {
      CirSroaCand *cd = &cands[c];
      if (cd->disqualified || cd->snapshot_block) continue;
      uint32_t csc = (fn->local_scope && cd->local_id < fn->local_scope_cap)
                         ? fn->local_scope[cd->local_id] : 0u;
      for (unsigned s = 0; s < cd->nslices; s++) {
        CirId nid = fn->next_id++;
        eb->inst[pos++] = (CirInst){
            .op = CIR_LOCAL,
            .subop = CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR |
                ((ssa_copy_out && (cd->copy_out || cd->word_copies || cd->full_copies) &&
                  cd->slices[s].ty.kind != CIR_FLOAT) ?
                 CIR_LOCAL_SROA_COPY_OUT : 0),
            .id = nid,
            .type = cd->ptr_ty,
            .imm = cd->slices[s].size,
            .hi = cd->slices[s].size,
            .loc = cd->loc,
        };
        if (csc) cir_sroa_set_scope(fn, nid, csc);
        cd->slices[s].new_local = nid;
      }
    }
  }

  for (size_t b = 0; b < fn->len; b++) {
    CirBlock *bb = &fn->blocks[b];
    size_t extra = growth ? growth[b] : 0;
    if (extra) memmove(bb->inst + extra, bb->inst, bb->len * sizeof *bb->inst);
    size_t out = 0;
    CirType u64_ty = {.kind = CIR_INT, .flags = CIR_UNSIGNED, .bits = 64, .size = 8, .align = 8};
    for (size_t k = 0; k < bb->len; k++) {
      CirInst inst = bb->inst[extra + k];
      /* Drop the old aggregate local and its derived pointer chain. */
      if (inst.id && inst.id < max_id && root_cand[inst.id] >= 0 &&
          !cands[root_cand[inst.id]].disqualified &&
          (inst.op == CIR_LOCAL || inst.op == CIR_PTRADD || inst.op == CIR_CAST))
        continue;
      int root = inst.op == CIR_COPY ? cir_sroa_copy_root(&inst, root_cand, cands) : -1;
      if (root >= 0) {
        CirSroaCand *cd = &cands[root];
        bool outwards = (root == root_cand[inst.b]);
        CirId external = outwards ? inst.a : inst.b;
        /* Only a local-to-local copy can expose a previously rejected
         * destination. Avoid reanalyzing unrelated functions. */
        if (retry && outwards && root_cand[external] >= 0) *retry = true;
        for (unsigned s = 0; s < cd->nslices; s++) {
          if (!outwards && (cd->replaced & (1u << s))) continue;
          const CirSroaSlice *sl = &cd->slices[s];
          /* This COPY already names the subobject on the private side
           * and the exact destination on the external side. Preserve its
           * one-byte alignment; no other slice is observed or transferred. */
          if (outwards && cd->word_copies) {
            if (ptr_off[inst.b]!=sl->off || sl->size!=inst.type.size) continue;
            CirId ld_id=fn->next_id++;
            bb->inst[out++]=(CirInst){.op=CIR_LOAD,.id=ld_id,.type=sl->ty,
                                      .a=sl->new_local,.loc=inst.loc};
            CirType word=sl->ty;word.align=inst.type.align;
            bb->inst[out++]=(CirInst){.op=CIR_STORE,.type=word,.a=external,
                                      .b=ld_id,.loc=inst.loc};
            continue;
          }
          CirId addr = external;
          int64_t off = cd->snapshot_block ? 8 * s : sl->off;
          if (off != 0) {
            CirId off_id = fn->next_id++;
            bb->inst[out++] = (CirInst){.op = CIR_CONST, .id = off_id, .type = u64_ty,
                                        .imm = (uint64_t)off, .loc = inst.loc};
            CirId ptr_id = fn->next_id++;
            bb->inst[out++] = (CirInst){.op = CIR_PTRADD, .id = ptr_id, .type = cd->ptr_ty,
                                        .a = external, .b = off_id, .loc = inst.loc};
            addr = ptr_id;
          }
          if (cd->snapshot_block) {
            CirType word = u64_ty;
            word.align = inst.type.align;
            if (outwards) {
              bb->inst[out++] = (CirInst){.op = CIR_STORE, .type = word, .a = addr,
                                          .b = cd->words[s], .loc = inst.loc};
            } else {
              cd->words[s] = fn->next_id++;
              bb->inst[out++] = (CirInst){.op = CIR_LOAD, .type = word, .a = addr,
                                          .id = cd->words[s], .loc = inst.loc};
            }
            continue;
          }
          CirId ld_id = fn->next_id++;
          CirType read=sl->ty, write=sl->ty;
          if(cd->full_copies){
            /* The external COPY may explicitly be unaligned. Do not invent
               an alignment stronger than either its base or this offset. */
            CirType *ext=outwards?&write:&read;
            if(inst.type.align<ext->align)ext->align=inst.type.align;
            while(ext->align>1 && (off % ext->align))ext->align/=2;
          }else if(!outwards&&cd->word_copies&&inst.type.align<read.align)read.align=inst.type.align;
          bb->inst[out++] = (CirInst){.op = CIR_LOAD, .id = ld_id, .type = read,
                                      .a = outwards ? sl->new_local : addr, .loc = inst.loc};
          bb->inst[out++] = (CirInst){.op = CIR_STORE, .id = 0, .type = write,
                                      .a = outwards ? addr : sl->new_local, .b = ld_id, .loc = inst.loc};
        }
        continue;
      }
      if ((inst.op == CIR_LOAD || inst.op == CIR_STORE) &&
          inst.a && inst.a < max_id && root_cand[inst.a] >= 0 &&
          !cands[root_cand[inst.a]].disqualified) {
        CirSroaCand *cd = &cands[root_cand[inst.a]];
        int64_t off = ptr_off[inst.a];
        if (cd->snapshot_block) {
          cd->words[off / 8] = inst.b;
          continue;
        }
        if (inst.op == CIR_STORE && (cd->zero4 || cd->zero8) &&
            cir_sroa_zero_store(&inst, off, cd->local_size, max_id, chas, cval)) {
          int64_t end = off + (int64_t)inst.type.size;
          for (unsigned s = 0; s < cd->nslices; s++) {
            const CirSroaSlice *sl = &cd->slices[s];
            if (off <= sl->off && sl->off + (int64_t)sl->size <= end) {
              CirId zid = fn->next_id++;
              bb->inst[out++] = (CirInst){
                  .op = sl->ty.kind == CIR_FLOAT ? CIR_FCONST : CIR_CONST,
                  .id = zid, .type = sl->ty, .imm = 0, .hi = 0, .loc = inst.loc,
              };
              bb->inst[out++] = (CirInst){
                  .op = CIR_STORE, .type = sl->ty,
                  .a = sl->new_local, .b = zid, .loc = inst.loc,
              };
            }
          }
          continue;
        }
        for (unsigned s = 0; s < cd->nslices; s++) {
          if (cd->slices[s].off == off) {
            inst.a = cd->slices[s].new_local;
            break;
          }
        }
      }
      bb->inst[out++] = inst;
    }
    bb->len = out;
  }

  free(cands); free(growth); free(root_cand); free(ptr_off); free(cval); free(chas);
  if (locals_split_out) *locals_split_out += admitted;
  if (slices_created_out) *slices_created_out += total_slices;
  return true;

decline:
  free(cands); free(growth); free(root_cand); free(ptr_off); free(cval); free(chas);
  return dedup;
}

static inline bool cir_sroa_function(CirFn *fn,bool copy_out,bool snapshot,unsigned *locals,
                                     unsigned *slices,bool *retry){
  return cir_sroa_function_mode(fn,false,copy_out,snapshot,false,locals,slices,retry);
}
static bool cir_sroa_module(CirModule *m,bool *touched,bool copy_out,bool snapshot,bool labels,
                            bool ssa_copy_out) {
  if (!m) return false;
  bool any = false;
  unsigned total_locals = 0, total_slices = 0;
  for (size_t f = 0; f < m->len; f++) {
    bool fn_any = false;
    /* A successful split exposes later compounds. Retry only when the previous
     * sweep changed storage; the cap bounds compile work on pathological TUs. */
    for (unsigned pass = 0; pass < 8; pass++) {
      bool retry = false;
      if (!cir_sroa_function_mode(m->fns[f],labels,copy_out,snapshot,ssa_copy_out,
                                  &total_locals,&total_slices,&retry))
        break;
      fn_any = true;
      if (!retry) break;
    }
    if (fn_any) {
      if (touched) touched[f] = true;
      any = true;
    }
  }
  static int sroa_trace = -1;
  if (sroa_trace < 0) sroa_trace = getenv("AIR_SROA_TRACE") != NULL;
  if (any && sroa_trace)
    fprintf(stderr, "AIR_SROA_TRACE locals_split=%u slices_created=%u\n",
            total_locals, total_slices);
  return any;
}
