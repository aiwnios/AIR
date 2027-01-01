/* Determine which integer parameters of f control a branch, switch, select,
 * shift count, or divisor (directly or through a single-store private local). */
static uint32_t cir_spec_sensitive_params(const CirFn *f) {
  if (!f || !f->len || !f->next_id || f->next_id > CIR_SPEC_MAX_CLONE_IDS ||
      !f->nparams || f->nparams > CIR_SPEC_MAX_CLONE_PARAMS)
  return 0;
  size_t n = (size_t)f->next_id + 1u;
  uint32_t dep[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};
  uint32_t loc_dep[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};
  uint8_t loc_stores[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};
  uint8_t loc_esc[CIR_SPEC_MAX_CLONE_IDS + 1] = {0};

  /* Pass 1: find single-store non-escaping locals holding a param value. */
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_PARAM && i->id && i->id < n && i->imm < f->nparams &&
          cir_spec_int_type(f->params[i->imm])) {
        dep[i->id] = 1u << (unsigned)i->imm;
      } else if (i->op == CIR_STORE && i->a < n && i->b < n) {
        if (loc_stores[i->a] < 2) loc_stores[i->a]++;
        loc_dep[i->a] = dep[i->b];
      } else if (i->op != CIR_LOAD && i->op != CIR_LOCAL) {
        if (i->a < n) loc_esc[i->a] = 1;
        if (i->b < n) loc_esc[i->b] = 1;
        size_t na = cir_nargs(i);
        for (size_t z = 0; z < na; z++) {
          CirId a = cir_arg(i, z);
          if (a < n) loc_esc[a] = 1;
        }
      }
    }
  }
  uint32_t sens = 0;
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOAD && i->id && i->id < n && i->a < n &&
          loc_stores[i->a] == 1 && !loc_esc[i->a]) {
        dep[i->id] |= loc_dep[i->a];
      } else if (i->id && i->id < n) {
        switch (i->op) {
          case CIR_CAST : case CIR_NEG : case CIR_BNOT :
          if (i->a < n) dep[i->id] |= dep[i->a];
          break;
          case CIR_ADD : case CIR_SUB : case CIR_MUL : case CIR_AND : case CIR_OR :
          case CIR_XOR : case CIR_EQ : case CIR_NE : case CIR_LT : case CIR_LE :
          case CIR_GT : case CIR_GE :
          if (i->a < n) dep[i->id] |= dep[i->a];
          if (i->b < n) dep[i->id] |= dep[i->b];
          break;
          case CIR_SHL : case CIR_SHR : case CIR_DIV : case CIR_MOD :
          if (i->b < n) sens |= dep[i->b];
          if (i->a < n) dep[i->id] |= dep[i->a];
          if (i->b < n) dep[i->id] |= dep[i->b];
          break;
          case CIR_SELECT :
          if (i->yes < n) sens |= dep[i->yes];
          if (i->a < n) dep[i->id] |= dep[i->a];
          if (i->b < n) dep[i->id] |= dep[i->b];
          break;
          default : break;
        }
      }
      if ((i->op == CIR_BRANCH || i->op == CIR_SWITCH) && i->a < n)
      sens |= dep[i->a];
    }
  }
  return sens;
}

static bool cir_spec_cloneable(const CirFn *f, unsigned *ninsts_out) {
  if (!f || !f->internal || f->weak || f->noipa || f->noinline || f->retain ||
      f->variadic || f->ms_abi || f->gnu_setjmp || f->has_alloca || f->section ||
      f->ninline_homes || !f->len || f->len > CIR_SPEC_MAX_CLONE_BLOCKS ||
      !f->next_id || f->next_id > CIR_SPEC_MAX_CLONE_IDS ||
      !f->nparams || f->nparams > CIR_SPEC_MAX_CLONE_PARAMS)
  return false;
  unsigned total = 0;
  for (size_t b = 0; b < f->len; b++) {
    total += (unsigned)f->blocks[b].len;
    if (total > CIR_SPEC_MAX_CLONE_INSTS) return false;
    for (size_t k = 0; k < f->blocks[b].len; k++) {
      switch (f->blocks[b].inst[k].op) {
        case CIR_ASM : case CIR_INDIRECT_JUMP : case CIR_LABEL_MARK :
        case CIR_LABEL_ADDR : case CIR_GNU_SETJMP : case CIR_GNU_LONGJMP :
        case CIR_VLA_ALLOC : case CIR_STACK_SAVE : case CIR_STACK_RESTORE :
        case CIR_ALLOCA : case CIR_VA_START : case CIR_VA_ARG :
        case CIR_VA_COPY : case CIR_VA_END :
        return false;
        default : break;
      }
    }
  }
  if (ninsts_out) *ninsts_out = total;
  return total > 0;
}

static bool cir_spec_name_exists(const CirModule *m, const char *name) {
  for (size_t i = 0; i < m->len; i++)
  if (!strcmp(m->fns[i]->name, name)) return true;
  for (size_t i = 0; i < m->ndata; i++)
  if (m->data[i].name && !strcmp(m->data[i].name, name)) return true;
  for (size_t i = 0; i < m->nlinks; i++)
  if (m->links[i].name && !strcmp(m->links[i].name, name)) return true;
  return false;
}

static CirFn *cir_spec_clone_fn(CirModule *m, const CirFn *src, unsigned serial,
                                uint32_t mask, const uint64_t *vals) {
  char buf[512];
  for (;; serial++) {
    int n = snprintf(buf, sizeof buf, "%s__air_spec_%u", src->name, serial);
    if (n <= 0 || (size_t)n >= sizeof buf) return NULL;
    if (!cir_spec_name_exists(m, buf)) break;
  }
  char *cname = fe_copy(buf, strlen(buf));
  CirFn *dst = cir_function(m, cname, src->result, src->params, src->nparams,
                            true, false);
  dst->loc = src->loc;
  dst->alignment = src->alignment;
  dst->lto_sig = src->lto_sig;
  dst->maybe_unused_private = true;
  dst->x64_vector_on = src->x64_vector_on;
  dst->x64_vector_off = src->x64_vector_off;
  dst->x64_isa = src->x64_isa;
  dst->x64_isa_valid = src->x64_isa_valid;
  dst->source_restrict_byte_pair = src->source_restrict_byte_pair;
  dst->source_heat = src->source_heat;
  dst->inline_hint = src->inline_hint;
  dst->always_inline = src->always_inline;
  dst->has_escape_facts = src->has_escape_facts;
  if (src->param_restrict && src->nparams) {
    dst->param_restrict = fe_alloc(src->nparams * sizeof *dst->param_restrict);
    memcpy(dst->param_restrict, src->param_restrict,
           src->nparams * sizeof *dst->param_restrict);
  }
  for (size_t b = 0; b < src->len; b++) {
    cir_block(dst);
    const CirBlock *sb = &src->blocks[b];
    CirBlock *db = &dst->blocks[b];
    if (sb->len) {
      db->inst = fe_alloc(sb->len * sizeof *db->inst);
      memcpy(db->inst, sb->inst, sb->len * sizeof *db->inst);
      db->len = db->cap = sb->len;
    }
  }
  dst->next_id = src->next_id;

  /* Substitute specialized parameters with CIR_CONST and fold. */
  for (size_t b = 0; b < dst->len; b++) {
    CirBlock *db = &dst->blocks[b];
    for (size_t k = 0; k < db->len; k++) {
      CirInst *i = &db->inst[k];
      if (i->op == CIR_PARAM && i->imm < dst->nparams &&
          (mask & (1u << (unsigned)i->imm))) {
        CirInst rep = {
          .loc = i->loc, .type = i->type, .id = i->id,
          .op = CIR_CONST, .imm = vals[i->imm], .hi = 0
        };
        *i = rep;
      }
    }
  }
  cir_spec_fold_fn(dst);
  return dst;
}

typedef struct {
  uint32_t mask;
  uint64_t vals[CIR_SPEC_MAX_CLONE_PARAMS];
  unsigned count;
  unsigned hot_weight; /* loop-depth & heat-weighted call frequency */
  const char *clone_name;
} CirSpecVariant;

static bool cir_spec_variant_matches(const CirSpecVariant *v,uint32_t mask,
                                      const uint64_t *vals,size_t nparams) {
  if (v->mask!=mask)return false;
  for (size_t p=0;p<nparams;p++)
  if ((mask&(1u<<(unsigned)p))&&v->vals[p]!=vals[p])return false;
  return true;
}

#include "cir_spec_depths.h"

/* Collect per-id constant map for a caller function. */
/* Folding replaces instructions in place and never moves or deletes calls.
 * Keep call order (including block numbers for heat weighting), and refresh
 * argument facts only when the caller changes. Clones have their own sites. */
typedef struct {
  CirInst *call;
  size_t block;
  int target;
  uint32_t known, forwarded;
  uint64_t vals[CIR_SPEC_MAX_PARAMS];
} CirSpecSite;

typedef struct {
  CirSpecSite *sites;
  size_t len, cap;
} CirSpecCalls;

static void cir_spec_record(CirSpecCalls *calls, CirInst *call, size_t block, int target) {
  if (calls->len == calls->cap) {
    size_t cap = calls->cap ? calls->cap * 2 : 2;
    if (cap < calls->cap || cap > SIZE_MAX / sizeof *calls->sites)
    fe_error(call->loc, "too many specialization sites");
    CirSpecSite *sites = realloc(calls->sites, cap * sizeof *sites);
    if (!sites) fe_error(call->loc, "out of memory");
    calls->sites = sites;
    calls->cap = cap;
  }
  calls->sites[calls->len++] = (CirSpecSite){.call = call, .block = block,
    .target = target};
}

static void cir_spec_refresh(const CirModule *m, size_t fi, CirSpecCalls *calls) {
  const CirFn *f = m->fns[fi];
  if (!calls->len) return;
  size_t n = (size_t)f->next_id + 1;
  typedef struct {
    const CirInst *def;
    uint64_t value;
  } Fact;
  Fact *facts = calloc(n, sizeof *facts);
  if (!facts) fe_error(f->loc, "out of memory");
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (!i->id || i->id >= n) continue;
      if (i->op == CIR_PARAM)
      facts[i->id].def = i;
      else if (i->op == CIR_CONST && cir_spec_int_type(i->type))
      facts[i->id] = (Fact){i, cir_spec_norm(i->imm, i->type)};
      else if (i->op == CIR_CAST && i->a < n && facts[i->a].def &&
               facts[i->a].def->op != CIR_PARAM && cir_spec_int_type(i->type))
      facts[i->id] = (Fact){
        i, cir_spec_norm(facts[i->a].value, i->type)
      };
    }
  }
  for (size_t j = 0; j < calls->len; j++) {
    CirSpecSite *site = &calls->sites[j];
    const CirFn *callee = m->fns[site->target];
    const CirId *args = cir_args(site->call);
    site->known = site->forwarded = 0;
    for (size_t p = 0; p < callee->nparams; p++) {
      if (args[p] >= n) continue;
      Fact arg = facts[args[p]];
      if (!arg.def) continue;
      if (arg.def->op == CIR_PARAM) {
        if (callee == f && arg.def->imm == p) site->forwarded |= 1u << p;
      } else if (cir_spec_same_int_type(arg.def->type, callee->params[p])) {
        site->known |= 1u << p;
        site->vals[p] = cir_spec_norm(arg.value, callee->params[p]);
      }
    }
  }
  free(facts);
}

static bool cir_spec_call_matches_fn(const CirInst *i, const CirFn *callee) {
  if (i->op != CIR_CALL || !i->sym || i->a || i->b ||
      !cir_private_direct_call(i) || cir_variadic(i) || cir_ms_abi(i))
  return false;
  if (cir_nargs(i) != callee->nparams) return false;
  const CirType *at = cir_arg_types(i);
  if (callee->nparams && !at) return false;
  for (size_t p = 0; p < callee->nparams; p++) {
    if (at[p].kind != callee->params[p].kind ||
        at[p].bits != callee->params[p].bits ||
        at[p].size != callee->params[p].size ||
        (at[p].flags & (CIR_UNSIGNED | CIR_BOOL)) !=
        (callee->params[p].flags & (CIR_UNSIGNED | CIR_BOOL)))
    return false;
  }
  return true;
}

static void cir_spec_rescan_caller(const CirModule *m, size_t fi,
                                   const int *htab, size_t hcap,
                                   const uint8_t *escaped, CirSpecCalls *calls) {
  calls->len = 0;
  const CirFn *caller = m->fns[fi];
  if (!caller || !caller->next_id) return;
  for (size_t b = 0; b < caller->len; b++) {
    CirBlock *bb = &caller->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      CirInst *i = &bb->inst[k];
      if (i->op != CIR_CALL || !i->sym) continue;
      int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
      if (idx < 0 || escaped[idx]) continue;
      if (cir_spec_call_matches_fn(i, m->fns[idx]))
      cir_spec_record(calls, i, b, idx);
    }
  }
}

/* Check if a target block (following at most 2 trivial CIR_JUMP forwarders)
 * unconditionally returns a compile-time integer constant or is unreachable.
 * Returns: 1 = const return (*val_out normalized to ret_ty), 2 = unreachable, 0 = other. */
static int cir_spec_const_ret_block(const CirFn *f, CirId blk_id, CirType ret_ty,
                                    uint64_t *val_out) {
  for (unsigned hop = 0; hop < 256; hop++) {
    if (!blk_id || blk_id > f->len) return 0;
    const CirBlock *bb = &f->blocks[blk_id - 1u];
    if (!bb->len) return 0;
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (bb->len == 1 && t->op == CIR_JUMP) {
      blk_id = t->yes;
      continue;
    }
    if (bb->len == 1 && (t->op == CIR_UNREACHABLE || t->op == CIR_SOURCE_UNREACHABLE))
    return 2;
    if (t->op != CIR_RETURN || !t->a || bb->len > 8) return 0;
    CirId ids[8];
    uint64_t vals[8];
    unsigned n = 0;
    for (size_t k = 0; k + 1u < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (!i->id || !cir_spec_int_type(i->type)) return 0;
      uint64_t v = 0;
      if (i->op == CIR_CONST) {
        v = cir_spec_norm(i->imm, i->type);
      } else if (i->op == CIR_CAST || i->op == CIR_NEG || i->op == CIR_BNOT) {
        bool found = false;
        for (unsigned j = 0; j < n; j++)
        if (ids[j] == i->a) {
          v = vals[j];
          found = true;
          break;
        }
        if (!found) return 0;
        if (i->op == CIR_NEG) v = 0ULL - v;
        else if (i->op == CIR_BNOT) v = ~v;
        v = cir_spec_norm(v, i->type);
      } else {
        return 0;
      }
      ids[n] = i->id;
      vals[n++] = v;
    }
    for (unsigned j = 0; j < n; j++) {
      if (ids[j] == t->a) {
        *val_out = cir_spec_norm(vals[j], ret_ty);
        return 1;
      }
    }
    return 0;
  }
  return 0;
}

/* Lower dense pure constant-return CIR_SWITCH statements (e.g. air_arity,
 * opcode-property tables) into compact static readonly LUT lookups so they
 * execute branchlessly and become small enough for the CIR inliner. */
static bool cir_spec_switch_to_lut(CirModule *m, bool *touched) {
  if (!m || !m->len) return false;
  bool any = false;
  unsigned serial = 0;
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || !f->len || f->noipa || f->len > 512 || !f->next_id ||
        f->next_id > 32768 || !cir_spec_int_type(f->result))
    continue;
    bool has_indirect = false;
    for (size_t b = 0; b < f->len && !has_indirect; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        CirOp op = bb->inst[k].op;
        if (op == CIR_LABEL_MARK || op == CIR_LABEL_ADDR ||
            op == CIR_INDIRECT_JUMP || cir_returns_twice(&bb->inst[k])) {
          has_indirect = true;
          break;
        }
      }
    }
    if (has_indirect) continue;

    bool fn_changed = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      if (!bb->len) continue;
      CirInst term = bb->inst[bb->len - 1u];
      if (term.op != CIR_SWITCH || !term.dispatch || !term.a) continue;
      const CirSwitch *sw = term.dispatch;
      if (sw->count < 8 || sw->count > 256) continue;
      uint64_t min_ord = cir_switch_order(sw->cases[0].key);
      uint64_t max_ord = cir_switch_order(sw->cases[sw->count - 1u].key) +
      sw->cases[sw->count - 1u].span;
      if (max_ord < min_ord || max_ord - min_ord > 255u) continue;
      size_t nentries = (size_t)(max_ord - min_ord) + 1u;

      uint64_t fb_val = 0;
      int fb_kind = cir_spec_const_ret_block(f, sw->fallback, f->result, &fb_val);
      if (!fb_kind) continue;

      uint64_t table_vals[256];
      for (size_t e = 0; e < nentries; e++) table_vals[e] = fb_val;
      bool all_const = true;
      for (size_t c = 0; c < sw->count; c++) {
        uint64_t cv = 0;
        if (cir_spec_const_ret_block(f, sw->cases[c].target, f->result, &cv) != 1) {
          all_const = false;
          break;
        }
        uint64_t lo = cir_switch_order(sw->cases[c].key) - min_ord;
        uint64_t sp = sw->cases[c].span;
        if (lo >= nentries || sp >= nentries - lo) {
          all_const = false;
          break;
        }
        for (uint64_t d = 0; d <= sp; d++) table_vals[lo + d] = cv;
      }
      if (!all_const) continue;

      /* Find the key's defining type so we sign/zero-extend identically to CIR_SWITCH. */
      CirType key_ty = {0};
      for (size_t bk = 0; bk < f->len && !key_ty.kind; bk++) {
        const CirBlock *kb = &f->blocks[bk];
        for (size_t kk = 0; kk < kb->len; kk++) {
          if (kb->inst[kk].id == term.a) {
            key_ty = kb->inst[kk].type;
            break;
          }
        }
      }
      if (!cir_spec_int_type(key_ty)) continue;

      /* Pick narrowest lossless integer element type for the readonly LUT. */
      bool fits_i8 = true, fits_u8 = true, fits_i16 = true, fits_u16 = true,
          fits_i32 = true, fits_u32 = true;
      bool res_uns = (f->result.flags & CIR_UNSIGNED) != 0;
      for (size_t e = 0; e < nentries; e++) {
        uint64_t v = table_vals[e];
        int64_t sv = (int64_t)v;
        if (res_uns) {
          if (v > UINT8_MAX) fits_u8 = false;
          if (v > UINT16_MAX) fits_u16 = false;
          if (v > UINT32_MAX) fits_u32 = false;
          fits_i8 = fits_i16 = fits_i32 = false;
        } else {
          if (sv < INT8_MIN || sv > INT8_MAX) fits_i8 = false;
          if (sv < INT16_MIN || sv > INT16_MAX) fits_i16 = false;
          if (sv < INT32_MIN || sv > INT32_MAX) fits_i32 = false;
          if (sv < 0 || sv > UINT8_MAX) fits_u8 = false;
          if (sv < 0 || sv > UINT16_MAX) fits_u16 = false;
          if (sv < 0 || sv > UINT32_MAX) fits_u32 = false;
        }
      }
      CirType elem_ty;
      if (fits_u8) elem_ty = (CirType){
        .kind = CIR_INT, .bits = 8, .size = 1, .align = 1, .flags = CIR_UNSIGNED
      };
      else if (fits_i8) elem_ty = (CirType){
        .kind = CIR_INT, .bits = 8, .size = 1, .align = 1
      };
      else if (fits_u16) elem_ty = (CirType){
        .kind = CIR_INT, .bits = 16, .size = 2, .align = 2,
        .flags = CIR_UNSIGNED
      };
      else if (fits_i16) elem_ty = (CirType){
        .kind = CIR_INT, .bits = 16, .size = 2, .align = 2
      };
      else if (fits_u32) elem_ty = (CirType){
        .kind = CIR_INT, .bits = 32, .size = 4, .align = 4,
        .flags = CIR_UNSIGNED
      };
      else if (fits_i32) elem_ty = (CirType){
        .kind = CIR_INT, .bits = 32, .size = 4, .align = 4
      };
      else continue;

      size_t elem_sz = elem_ty.size;
      size_t nbytes = nentries * elem_sz;
      unsigned char *raw = fe_alloc(nbytes);
      for (size_t e = 0; e < nentries; e++) {
        uint64_t v = table_vals[e];
        for (size_t j = 0; j < elem_sz; j++)
        raw[e * elem_sz + j] = (unsigned char)((v >> (j * 8u)) & 0xffu);
      }
      char namebuf[64];
      snprintf(namebuf, sizeof namebuf, ".c23.cir_lut.%zu.%u", fi, serial++);
      char *lut_name = fe_copy(namebuf, strlen(namebuf));
      cir_add_data(m, (CirData){
          .name = lut_name, .size = nbytes, .align = elem_ty.align,
          .bytes = raw, .internal = true, .readonly = true,
      });

      CirType u64_ty = {
        .kind = CIR_INT, .bits = 64, .size = 8, .align = 8,
        .flags = CIR_UNSIGNED
      };
      CirType i64_ty = {
        .kind = CIR_INT, .bits = 64, .size = 8, .align = 8
      };
      CirType i32_ty = {
        .kind = CIR_INT, .bits = 32, .size = 4, .align = 4
      };
      CirType u1_ty = {
        .kind = CIR_INT, .bits = 1, .size = 1, .align = 1,
        .flags = CIR_UNSIGNED | CIR_BOOL
      };
      CirType ptr_ty = {
        .kind = CIR_PTR, .bits = 64, .size = 8, .align = 8
      };
      SrcLoc loc = term.loc;
      CirId fb_blk = sw->fallback;
      uint64_t min_key = sw->cases[0].key;
      uint64_t span = max_ord - min_ord;

      /* Allocate lookup block before mutating block b (cir_block may realloc f->blocks). */
      CirId cur_blk = (CirId)(b + 1u);
      CirId lut_blk = cir_block(f);
      f->blocks[b].len--; /* remove CIR_SWITCH terminator */

      CirId k64 = term.a;
      if (key_ty.bits < 64 || !(key_ty.flags & CIR_UNSIGNED)) {
        if (!(key_ty.flags & CIR_UNSIGNED) && key_ty.bits < 64)
        k64 = cir_push(f, cur_blk, (CirInst){.op=CIR_CAST,.type=i64_ty,.loc=loc,.a=k64});
        k64 = cir_push(f, cur_blk, (CirInst){.op=CIR_CAST,.type=u64_ty,.loc=loc,.a=k64});
      }
      CirId off = k64;
      if (min_key != 0) {
        CirId mk = cir_push(f, cur_blk, (CirInst){.op=CIR_CONST,.type=u64_ty,.loc=loc,.imm=min_key});
        off = cir_push(f, cur_blk, (CirInst){.op=CIR_SUB,.type=u64_ty,.loc=loc,.a=k64,.b=mk});
      }
      if (fb_kind == 2) {
        cir_push(f, cur_blk, (CirInst){.op=CIR_JUMP,.loc=loc,.yes=lut_blk});
      } else {
        CirId sp_c = cir_push(f, cur_blk, (CirInst){.op=CIR_CONST,.type=u64_ty,.loc=loc,.imm=span});
        CirId cmp = cir_push(f, cur_blk, (CirInst){.op=CIR_LE,.type=i32_ty,.loc=loc,.a=off,.b=sp_c});
        CirId cond = cir_push(f, cur_blk, (CirInst){.op=CIR_CAST,.type=u1_ty,.loc=loc,.a=cmp});
        cir_push(f, cur_blk, (CirInst){.op=CIR_BRANCH,.loc=loc,.a=cond,.yes=lut_blk,.no=fb_blk});
      }

      CirId sym = cir_push(f, lut_blk, (CirInst){.op=CIR_SYMBOL,.type=ptr_ty,.loc=loc,.sym=lut_name});
      CirId boff = cir_push(f, lut_blk, (CirInst){.op=CIR_CAST,.type=i64_ty,.loc=loc,.a=off});
      if (elem_sz > 1) {
        CirId esz = cir_push(f, lut_blk, (CirInst){.op=CIR_CONST,.type=i64_ty,.loc=loc,.imm=elem_sz});
        boff = cir_push(f, lut_blk, (CirInst){.op=CIR_MUL,.type=i64_ty,.loc=loc,.a=boff,.b=esz});
      }
      CirId ptr = cir_push(f, lut_blk, (CirInst){.op=CIR_PTRADD,.type=ptr_ty,.loc=loc,.a=sym,.b=boff});
      CirId ld = cir_push(f, lut_blk, (CirInst){.op=CIR_LOAD,.type=elem_ty,.loc=loc,.a=ptr});
      CirId rv = ld;
      if (!cir_spec_same_int_type(elem_ty, f->result))
      rv = cir_push(f, lut_blk, (CirInst){.op=CIR_CAST,.type=f->result,.loc=loc,.a=ld});
      cir_push(f, lut_blk, (CirInst){.op=CIR_RETURN,.loc=loc,.a=rv});
      fn_changed = true;
      break;
    }
    if (fn_changed) {
      cir_spec_prune_cfg(f);
      any = true;
      if (touched && fi < m->len) touched[fi] = true;
    }
  }
  return any;
}
