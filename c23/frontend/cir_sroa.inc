/* Bounded local-struct / small-array Scalar Replacement of Aggregates (SROA)
 * on typed CIR, run right before scoped_mem2reg + AIR lowering.
 *
 * Splits non-escaping entry CIR_LOCALs (4..128 bytes) whose EVERY access is an
 * exact constant-offset non-overlapping scalar CIR_LOAD/CIR_STORE of consistent
 * type into independent scalar CIR_LOCALs, so downstream scoped_mem2reg
 * promotes struct fields (e.g. kiss_fft_cpx scratch[6], qoi_rgba_t, stb/lz4
 * local structs) directly into SSA registers with zero stack traffic. */

enum {
  CIR_SROA_MAX_CANDS = 64,
  CIR_SROA_MAX_SLICES = 32,
  CIR_SROA_MAX_BYTES = 128,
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

static bool cir_sroa_function(CirFn *fn, unsigned *locals_split_out,
                              unsigned *slices_created_out) {
  if (!fn || !fn->len || fn->ms_abi || fn->gnu_setjmp || fn->variadic ||
      fn->has_alloca || fn->noipa || fn->next_id <= 1 || fn->next_id > 65536)
    return false;
  /* Never touch functions with inline asm or indirect jumps. */
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = &fn->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      CirOp op = bb->inst[k].op;
      if (op == CIR_ASM || op == CIR_INDIRECT_JUMP || op == CIR_LABEL_ADDR ||
          op == CIR_ALLOCA || op == CIR_VLA_ALLOC || op == CIR_GNU_SETJMP)
        return false;
    }
  }

  CirId max_id = fn->next_id;
  CirSroaCand cands[CIR_SROA_MAX_CANDS];
  unsigned ncands = 0;

  /* Collect entry-block CIR_LOCAL candidates (4..128 bytes).
   * When CIR carries declaration-level escape facts, skip escaping objects
   * and already-scalar locals immediately without re-proving escape. */
  const CirBlock *entry = &fn->blocks[0];
  for (size_t k = 0; k < entry->len && ncands < CIR_SROA_MAX_CANDS; k++) {
    const CirInst *i = &entry->inst[k];
    if (i->op != CIR_LOCAL || !i->id || i->id >= max_id) continue;
    if (i->subop & (CIR_LOCAL_ADDR_TAKEN | CIR_LOCAL_SCALAR))
      continue;
    if (i->imm < 4 || i->imm > CIR_SROA_MAX_BYTES) continue;
    cands[ncands++] = (CirSroaCand){
        .local_id = i->id,
        .local_size = (unsigned)i->imm,
        .loc = i->loc,
        .ptr_ty = i->type,
    };
  }
  if (!ncands) return false;

  int16_t *root_cand = malloc((size_t)max_id * sizeof *root_cand);
  int64_t *ptr_off = calloc((size_t)max_id, sizeof *ptr_off);
  uint64_t *cval = calloc((size_t)max_id, sizeof *cval);
  uint8_t *chas = calloc((size_t)max_id, 1);
  if (!root_cand || !ptr_off || !cval || !chas) {
    free(root_cand); free(ptr_off); free(cval); free(chas);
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
          } else if (i->op == CIR_CAST && i->type.kind == CIR_PTR &&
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

  /* Pass 2: check every use of every candidate & derived pointer. */
  for (size_t b = 0; b < fn->len; b++) {
    const CirBlock *bb = &fn->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOAD) {
        if (i->a && i->a < max_id && root_cand[i->a] >= 0)
          cir_sroa_record_access(&cands[root_cand[i->a]], ptr_off[i->a], i->type);
        continue;
      }
      if (i->op == CIR_STORE) {
        /* Storing a derived pointer as data escapes it. */
        cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
        if (i->a && i->a < max_id && root_cand[i->a] >= 0)
          cir_sroa_record_access(&cands[root_cand[i->a]], ptr_off[i->a], i->type);
        continue;
      }
      if (i->op == CIR_PTRADD) {
        cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
        if (i->a && i->a < max_id && root_cand[i->a] >= 0 &&
            (!i->id || i->id >= max_id || root_cand[i->id] != root_cand[i->a]))
          cands[root_cand[i->a]].disqualified = true;
        continue;
      }
      if (i->op == CIR_CAST) {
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
        if (dc >= 0 && sc < 0 && ptr_off[i->a] == 0 &&
            !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
            i->type.size == cands[dc].local_size && cands[dc].ncopies < 4) {
          cands[dc].ncopies++;
          continue;
        }
        cir_sroa_disqualify_if(i->a, root_cand, max_id, cands);
        cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
        continue;
      }
      /* Any other instruction touching a candidate pointer disqualifies it. */
      cir_sroa_disqualify_if(i->a, root_cand, max_id, cands);
      cir_sroa_disqualify_if(i->b, root_cand, max_id, cands);
      if (i->op == CIR_CALL) {
        size_t na = cir_nargs(i);
        const CirId *args = cir_args(i);
        for (size_t a = 0; a < na; a++)
          cir_sroa_disqualify_if(args[a], root_cand, max_id, cands);
      }
    }
  }

  /* Admit only candidates with >=2 slices or a single sub-slice smaller than
   * the aggregate, and never touch callback inline_homes metadata. */
  for (size_t h = 0; h < fn->ninline_homes; h++)
    cir_sroa_disqualify_if(fn->inline_homes[h], root_cand, max_id, cands);

  unsigned admitted = 0, total_slices = 0;
  for (unsigned c = 0; c < ncands; c++) {
    CirSroaCand *cd = &cands[c];
    if (cd->disqualified || cd->nslices == 0 ||
        (cd->nslices == 1 && cd->slices[0].size == cd->local_size) ||
        (cd->ncopies > 0 && cd->nslices > 8)) {
      cd->disqualified = true;
      continue;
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
    admitted++;
    total_slices += cd->nslices;
  }
  if (!admitted) {
    free(root_cand); free(ptr_off); free(cval); free(chas);
    return false;
  }

  /* Pass 3: prepend scalar CIR_LOCALs at the start of entry block so every
   * access in bb1 and dominated blocks sees the definition first. */
  {
    CirBlock *eb = &fn->blocks[0];
    size_t need = eb->len + total_slices;
    if (need < eb->len || fn->next_id > UINT_MAX - total_slices) {
      free(root_cand); free(ptr_off); free(cval); free(chas);
      return false;
    }
    if (need > eb->cap) {
      size_t ncap = eb->cap ? eb->cap : 16;
      while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
          free(root_cand); free(ptr_off); free(cval); free(chas);
          return false;
        }
        ncap *= 2;
      }
      if (ncap > SIZE_MAX / sizeof *eb->inst) {
        free(root_cand); free(ptr_off); free(cval); free(chas);
        return false;
      }
      CirInst *p = realloc(eb->inst, ncap * sizeof *eb->inst);
      if (!p) {
        free(root_cand); free(ptr_off); free(cval); free(chas);
        return false;
      }
      eb->inst = p;
      eb->cap = ncap;
    }
    memmove(eb->inst + total_slices, eb->inst, eb->len * sizeof *eb->inst);
    eb->len += total_slices;
    size_t pos = 0;
    for (unsigned c = 0; c < ncands; c++) {
      CirSroaCand *cd = &cands[c];
      if (cd->disqualified) continue;
      for (unsigned s = 0; s < cd->nslices; s++) {
        CirId nid = fn->next_id++;
        eb->inst[pos++] = (CirInst){
            .op = CIR_LOCAL,
            .subop = CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR,
            .id = nid,
            .type = cd->ptr_ty,
            .imm = cd->slices[s].size,
            .hi = cd->slices[s].size,
            .loc = cd->loc,
        };
        cd->slices[s].new_local = nid;
      }
    }
  }

  for (size_t b = 0; b < fn->len; b++) {
    CirBlock *bb = &fn->blocks[b];
    /* Pre-count extra instructions needed for expanded CIR_COPY(dst, ext_src). */
    size_t extra = 0;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *inst = &bb->inst[k];
      if (inst->op == CIR_COPY && inst->a && inst->a < max_id &&
          root_cand[inst->a] >= 0 && !cands[root_cand[inst->a]].disqualified) {
        extra += (size_t)cands[root_cand[inst->a]].nslices * 4u;
      }
    }
    if (extra) {
      size_t need = bb->len + extra;
      if (need > bb->cap) {
        size_t ncap = bb->cap ? bb->cap : 16;
        while (ncap < need) ncap *= 2;
        CirInst *np = realloc(bb->inst, ncap * sizeof *bb->inst);
        if (!np) { free(root_cand); free(ptr_off); free(cval); free(chas); return false; }
        bb->inst = np;
        bb->cap = ncap;
      }
      /* Copy into temp buffer when expanding so we never overwrite unread tail. */
      CirInst *old = malloc(bb->len * sizeof *old);
      if (!old) { free(root_cand); free(ptr_off); free(cval); free(chas); return false; }
      memcpy(old, bb->inst, bb->len * sizeof *old);
      size_t old_len = bb->len, out = 0;
      CirType u64_ty = {.kind = CIR_INT, .flags = CIR_UNSIGNED, .bits = 64, .size = 8, .align = 8};
      for (size_t k = 0; k < old_len; k++) {
        CirInst inst = old[k];
        if (inst.id && inst.id < max_id && root_cand[inst.id] >= 0 &&
            !cands[root_cand[inst.id]].disqualified &&
            (inst.op == CIR_LOCAL || inst.op == CIR_PTRADD || inst.op == CIR_CAST))
          continue;
        if (inst.op == CIR_COPY && inst.a && inst.a < max_id &&
            root_cand[inst.a] >= 0 && !cands[root_cand[inst.a]].disqualified) {
          const CirSroaCand *cd = &cands[root_cand[inst.a]];
          for (unsigned s = 0; s < cd->nslices; s++) {
            const CirSroaSlice *sl = &cd->slices[s];
            CirId sptr = inst.b;
            if (sl->off != 0) {
              CirId off_id = fn->next_id++;
              bb->inst[out++] = (CirInst){.op = CIR_CONST, .id = off_id, .type = u64_ty,
                                          .imm = (uint64_t)sl->off, .loc = inst.loc};
              CirId ptr_id = fn->next_id++;
              bb->inst[out++] = (CirInst){.op = CIR_PTRADD, .id = ptr_id, .type = cd->ptr_ty,
                                          .a = inst.b, .b = off_id, .loc = inst.loc};
              sptr = ptr_id;
            }
            CirId ld_id = fn->next_id++;
            bb->inst[out++] = (CirInst){.op = CIR_LOAD, .id = ld_id, .type = sl->ty,
                                        .a = sptr, .loc = inst.loc};
            bb->inst[out++] = (CirInst){.op = CIR_STORE, .id = 0, .type = sl->ty,
                                        .a = sl->new_local, .b = ld_id, .loc = inst.loc};
          }
          continue;
        }
        if ((inst.op == CIR_LOAD || inst.op == CIR_STORE) &&
            inst.a && inst.a < max_id && root_cand[inst.a] >= 0 &&
            !cands[root_cand[inst.a]].disqualified) {
          const CirSroaCand *cd = &cands[root_cand[inst.a]];
          int64_t off = ptr_off[inst.a];
          for (unsigned s = 0; s < cd->nslices; s++) {
            if (cd->slices[s].off == off) {
              inst.a = cd->slices[s].new_local;
              break;
            }
          }
        }
        bb->inst[out++] = inst;
      }
      free(old);
      bb->len = out;
      continue;
    }
    size_t out = 0;
    for (size_t k = 0; k < bb->len; k++) {
      CirInst inst = bb->inst[k];
      /* Drop now-dead aggregate CIR_LOCAL and its derived PTRADD/CAST chains. */
      if (inst.id && inst.id < max_id && root_cand[inst.id] >= 0 &&
          !cands[root_cand[inst.id]].disqualified &&
          (inst.op == CIR_LOCAL || inst.op == CIR_PTRADD || inst.op == CIR_CAST)) {
        continue;
      }
      if ((inst.op == CIR_LOAD || inst.op == CIR_STORE) &&
          inst.a && inst.a < max_id && root_cand[inst.a] >= 0 &&
          !cands[root_cand[inst.a]].disqualified) {
        const CirSroaCand *cd = &cands[root_cand[inst.a]];
        int64_t off = ptr_off[inst.a];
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

  free(root_cand); free(ptr_off); free(cval); free(chas);
  if (locals_split_out) *locals_split_out += admitted;
  if (slices_created_out) *slices_created_out += total_slices;
  return true;
}

static bool cir_sroa_module(CirModule *m, bool *touched) {
  if (!m) return false;
  bool any = false;
  unsigned total_locals = 0, total_slices = 0;
  for (size_t f = 0; f < m->len; f++) {
    if (cir_sroa_function(m->fns[f], &total_locals, &total_slices)) {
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
