/* Stable-partition executed blocks before never-executed ones using PGO block
 * counts. Hot blocks keep their relative order, so every hot fallthrough edge
 * survives and any inserted jump lands on a cold edge; cold code sinks to the
 * end of the function. Returns a malloc'd permutation, or NULL to keep index
 * order (no profile, switches whose tables assume adjacency, or nothing cold). */
static unsigned *x64_pgo_block_order(const AirFunction *f) {
  if (!f->block_counts || f->nb < 2 || f->nswitches) return NULL;
  unsigned nb = f->nb;
  unsigned *order = (unsigned *)malloc((size_t)nb * sizeof *order);
  if (!order) return NULL;
  unsigned n = 0;
  order[n++] = 0; /* the entry block always stays first */
  for (unsigned k = 1; k < nb; k++)
  if (f->block_counts[k] > 0) order[n++] = k;
  unsigned n_hot = n;
  for (unsigned k = 1; k < nb; k++)
  if (f->block_counts[k] == 0) order[n++] = k;
  if (n_hot == nb) { /* nothing to sink */
    free(order);
    return NULL;
  }
  return order;
}

/* O1+ explicit-hint-only trace. No hints means no CFG walk and no allocation.
 * Keep entry first, never move an already visited block, and preserve lexical
 * fallthrough on all unannotated JNZs. Switches, label addresses, asm and
 * address-sensitive/unwind sites retain their original order. */
static unsigned *x64_source_block_order(const AirFunction *f) {
  if (!air_function_feature_enabled(f,AIR_OPT_FEATURE_SOURCE_HINTS)||!f->source_hints||
     f->block_counts||f->branch_prob||f->nb<2||f->nswitches||f->nasms||
     f->has_setjmp||f->x64_cfi||f->x64_debug)return NULL;
  int useful = 0;
  for (unsigned k=0;k<f->nb;k++) {
    if (f->block[k].exit==AIR_JMPI)return NULL;
    if (air_source_taken_hint(f,k)>501&&f->block[k].target!=k+1)useful = 1;
  }
  if (!useful)return NULL;
  for (unsigned v=0;v<f->nv;v++)if (f->v[v].op==AIR_LADDR)return NULL;
  unsigned *order = malloc((size_t)f->nb*sizeof *order);
  unsigned char *seen = calloc(f->nb,1);
  if (!order||!seen) {
    free(order);
    free(seen);
    return NULL;
  }
  unsigned n = 0;
  int changed = 0;
  for (unsigned seed=0;seed<f->nb;seed++) {
    unsigned k = seed;
    while (k<f->nb&&!seen[k]) {
      changed |= n != k;
      order[n++] = k;
      seen[k] = 1;
      const AirBlock *b = &f->block[k];
      if (b->exit==AIR_JNZ&&air_source_taken_hint(f,k)>501&&!seen[b->target])k =
          b->target;
      else if (b->exit==AIR_JNZ)k = air_jnz_false(b,k);
      else if (b->exit==AIR_NEXT)k++;
      else break;
    }
  }
  free(seen);
  if (!changed) {
    free(order);
    return NULL;
  }
  return order;
}

/* ---- I-cache-aware layout helpers (AIR_X64_OPT_ICACHE_LAYOUT) ---- */

/* Resolve once at layout admission. Direct generator clients may bypass
 * air_valid(); untagged old padding and invalid tagged payloads both use
 * the historical defaults, never an unchecked shift or padding count. */
static inline AirX64IcacheTuning x64_icache_tuning(const AirFunction *f) {
  if (air_function_feature_enabled(f,AIR_OPT_FEATURE_ICACHE_TUNING) &&
      air_x64_icache_tuning_valid(f->x64_icache_tuning))
  return f->x64_icache_tuning;
  return (AirX64IcacheTuning){0};
}

/* Intel-recommended multi-byte NOPs. Padding must decode cheaply even when a
 * cold predecessor makes it reachable. */
static void x64_pad_nops(X64Stream *s, unsigned bytes) {
  static const uint8_t nops[9][8] = {
    {0},
    {0x90},
    {0x66, 0x90},
    {0x0f, 0x1f, 0x00},
    {0x0f, 0x1f, 0x40, 0x00},
    {0x0f, 0x1f, 0x44, 0x00, 0x00},
    {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
    {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
    {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
  };
  while (bytes) {
    unsigned chunk = bytes > 8 ? 8 : bytes;
    x64_put(s, nops[chunk][0], 1);
    for (unsigned i = 1; i < chunk; i++) x64_put(s, nops[chunk][i], 1);
    bytes -= chunk;
  }
}

/* Keep a branch-only integer comparison in EFLAGS across exactly one
 * assigned integer variable copy. Do not sink the CMP: the copy may replace
 * an operand's register. The accepted VSET is emitted explicitly below as a
 * single MOV, not through the general rematerialization path (zero uses XOR).
 * Values and their uses are block-local in verified AIR. */
static int x64_cmp_var_copy(const AirFunction *f, const AirAllocation *a,
                            const AirBlock *b, unsigned cmp, int *pins_ok) {
  if (b->end - cmp > 5 || f->nasms || f->npins || f->x64_debug ||
      a->reg[cmp] < 0 || air_is_float_type(f->v[cmp].type)) return -1;
  int copy = -1;
  for (unsigned j = cmp + 1; j < b->end; ++j) {
    const AirValue *v = &f->v[j];
    if (!a->last[j] || v->op == AIR_NOP || v->op == AIR_IMM) continue;
    if (copy >= 0 || v->op != AIR_VSET || v->a == cmp || v->aux ||
        air_is_float_type(f->vars[v->imm].type) || air_is_float_type(f->v[v->a].type) ||
        x64_reg_at(a,v->a,j) < 0 ||
        (a->var_reg[v->imm] < 0 && a->var_slot[v->imm] < 0)) return -1;
    copy = (int)j;
  }
  if (copy < 0) return -1;
  /* Explicit physical register observers can exist without an npins entry. */
  if (*pins_ok < 0) {
    *pins_ok = 1;
    for (unsigned j = 0; j < f->nv; ++j)
    if (f->v[j].op == AIR_PIN_GET || f->v[j].op == AIR_PIN_SET ||
          f->v[j].op == AIR_PIN_ADDR) {
      *pins_ok = 0;
      break;
    }
  }
  return *pins_ok ? copy : -1;
}

/* A low-only load reads the same bytes at the original position, but its
 * upper register bits need not be sign-extended. A byte-only compare can
 * likewise omit the normalization after SETcc. Prove every syntactic use
 * is a real memory store of no more than the defined width; opaque operands,
 * promoted homes, live normalizations and wider observations veto. */
static inline uint64_t x64_block_use_bit(const AirBlock *b,unsigned id) {
  return id >= b->start && id < b->end && id-b->start < 64 ? UINT64_C(1)
      << (id-b->start) : 0;
}
typedef struct {
  uint64_t load8, load16, load32, cmp8;
} X64LowStoreSinks;
static X64LowStoreSinks x64_store_only_loads(const AirFunction *f,const X64Layout *L,const AirBlock *b) {
  X64LowStoreSinks out = {0};
  if (b->end>f->nv || b->end-b->start>64) return out;
  uint64_t l8 = 0, l16 = 0, l32 = 0, c8 = 0, s8 = 0, s16 = 0, s32 = 0;
  uint64_t reject = air_exit_has_value(b->exit) ? x64_block_use_bit(b,b->result) : 0,
      uses = reject;
  /* AIR values are local and every operand must precede its consumer. The
   * reverse walk sees all later syntactic uses, including ones hidden by
   * allocator folding. No last[] inference; no partial-load-width change. */
  for (unsigned i=b->end;i-- > b->start;) {
    const AirValue *v = &f->v[i];
    const uint64_t bit = x64_block_use_bit(b,i);
    if (v->op==AIR_LOAD && air_int_width(v->type)>=32) {
      if (v->aux==1||v->aux==(1|16))l8 |= bit;
      if (v->aux==(2|16))l16 |= bit;
      if (v->aux==(4|16))l32 |= bit;
    } else if (v->op==AIR_ICMP)c8 |= bit;
    if (v->op==AIR_CALL||v->op==AIR_RAW_ASM||v->op==AIR_PIN_GET||v->op==AIR_PIN_SET||
       v->op==AIR_PIN_ADDR) return out;
    int n = air_mode_arity(v->op, v->aux);
    if (n<0 || (n>=1&&(v->a<b->start||v->a>=i)) || (n>=2&&(v->b<b->start||v->b>=i)) ||
       (n==3&&(v->c<b->start||v->c>=i))) return out;
    if (n>=1) {
      uint64_t lhs = x64_block_use_bit(b,v->a);
      /* Direct scalar locals may leave dead SEXT or ZEXT after redirecting
       * the stores to the load. A live normalization still vetoes: other
       * selector rules can assume the load already performed it. */
      const AirValue *p = &f->v[v->a];
      int dead_normalize = (v->op == AIR_SEXT || v->op == AIR_ZEXT) &&
      (v->aux == 1 || v->aux == 2 || v->aux == 4) && air_int_width(v->type)
          >= 32 && !(uses&bit) &&
      p->op == AIR_LOAD && p->aux == (v->aux | (v->op == AIR_SEXT ? 16 : 0))
          && air_int_width(p->type) >= 32;
      if (!dead_normalize)reject |= lhs;
      uses |= lhs;
    }
    if (n>=2) {
      uint64_t rhs = x64_block_use_bit(b,v->b);
      uses |= rhs;
      if (v->op==AIR_STORE && (v->aux==1||v->aux==2||v->aux==4) && x64_promoted_frame_reg(f,L,v->a)<0) {
        if (v->aux==1)s8 |= rhs;
        else if (v->aux==2)s16 |= rhs;
        else s32 |= rhs;
      } else reject |= rhs;
    }
    if (n==3) {
      uint64_t third = x64_block_use_bit(b,v->c);
      uses |= third;
      reject |= third;
    }
  }
  uint64_t byte = s8&~(s16 | s32 | reject), word = (s8 | s16)&~(s32 | reject);
  out.load8 = l8&byte;
  out.load16 = l16&word;
  out.load32 = l32&(s8 | s16 | s32)&~reject;
  out.cmp8 = c8&byte;
  return out;
}

static inline void x64_vzeroupper(X64Stream *s) {
  x64_put(s, 0xc5, 1);
  x64_put(s, 0xf8, 1);
  x64_put(s, 0x77, 1);
}

static inline int x64_op_uses_ymm(const AirFunction *f, const AirValue *v) {
  if (air_val_vec_bytes(v) >= 32u ||
      v->op == AIR_V256_FMADD_RR ||
      (v->op == AIR_V128_STORE && v->b < f->nv && air_val_vec_bytes(&f->v[v->b]) >= 32u) ||
      ((v->op == AIR_VEC_CMP_MASK || v->op == AIR_SVEC_REDUCE) &&
       v->a < f->nv && air_val_vec_bytes(&f->v[v->a]) >= 32u) ||
      v->op == AIR_V256_LANE_MEM || v->op == AIR_X64_V256_CMP ||
      v->op == AIR_X64_V256_MOVEMASK)
  return 1;
  if (v->op == AIR_VSET && v->imm < f->nvars &&
      air_var_vec_bytes(&f->vars[v->imm]) >= 32u)
  return 1;
  if (v->op == AIR_V128_FMA_ACCUM_MEM && (v->imm & 32u))
  return 1;
  if ((v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL) &&
      !f->x64_no_sse && (f->target_features & AIR_FEATURE_AVX2) &&
      v->imm >= 32 && v->imm <= 128)
  return 1;
  return 0;
}

static inline int x64_op_uses_legacy_sse(const AirFunction *f, const AirValue *v) {
  if (x64_op_uses_ymm(f, v)) return 0;
  if (air_is_xmm_type(v->type)) return 1;
  switch (v->op) {
    case AIR_FADD : case AIR_FSUB : case AIR_FMUL : case AIR_FDIV :
    case AIR_FNEG : case AIR_FABS : case AIR_FSQRT : case AIR_FCMP :
    case AIR_I2F : case AIR_U2F : case AIR_F2I : case AIR_F2U : case AIR_FCONVERT :
    case AIR_BITCAST_I2F : case AIR_BITCAST_F2I :
    case AIR_V128_LOAD : case AIR_V128_STORE : case AIR_V128_BIN_RR :
    case AIR_V128_LANE_RR : case AIR_V128_SPLAT_RR : case AIR_VEC_CMP_MASK :
    case AIR_V128_BIN_MEM : case AIR_V128_LANE_MEM : case AIR_V128_FMA_ACCUM_MEM :
    case AIR_X64_V128_CMP : case AIR_X64_V128_MOVEMASK :
    case AIR_X64_V128_SHR_BYTES : case AIR_X64_V128_MOVNTDQ :
    case AIR_MEMCPY_SMALL : case AIR_MEMSET_SMALL : case AIR_MEMCMP_SMALL :
    case AIR_CALL : case AIR_RAW_ASM :
    return 1;
    case AIR_LOAD : case AIR_STORE :
    return ((unsigned)v->aux & 32u) != 0;
    case AIR_VSET :
    return v->imm < f->nvars && air_is_xmm_type(f->vars[v->imm].type);
    default :
    return 0;
  }
}

static inline unsigned x64_peel_ext_copies(const AirFunction *f,unsigned id) {
  for (unsigned n=0;n<8 && id<f->nv && f->v[id].op==AIR_COPY;n++) {
    unsigned src = f->v[id].a;
    if (src>=id) break;
    if (air_int_width(f->v[id].type)==64 && air_int_width(f->v[src].type)==32) break;
    id = src;
  }
  return id;
}

static inline int x64_val_already_zext(const AirFunction *f, unsigned id, int w) {
  id = x64_peel_ext_copies(f,id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  uint64_t mask = (UINT64_C(1) << ((unsigned)w * 8u)) - 1u;
  switch (p->op) {
    case AIR_LOAD : {
      unsigned lw = (unsigned)p->aux & 15u;
      return !((unsigned)p->aux &(16u | 32u)) && lw > 0 && lw <= (unsigned)w;
    }
    case AIR_COPY :
    return w == 4 && air_int_width(p->type) == 64 &&
    p->a < f->nv && f->v[p->a].type == AIR_U32;
    case AIR_ZEXT :
    return p->aux > 0 && p->aux <= w;
    case AIR_ICMP : case AIR_FCMP : case AIR_ZERO : return 1;
    case AIR_WORD_BUILTIN :
    return air_word_builtin_is(p,AIR_WORD_OP_CTZ)||air_word_builtin_is(p,AIR_WORD_OP_BSR);
    case AIR_IMM :
    return !p->symbol_kind &&
    (air_int_width(p->type) == 32 ? (w == 4 || (p->imm & UINT32_MAX) <= mask)
        : p->imm <= mask);
    case AIR_ADD : case AIR_SUB : case AIR_MUL : case AIR_OR : case AIR_XOR :
    case AIR_NEG : case AIR_BNOT : case AIR_UDIV : case AIR_UMOD :
    /* Native 32-bit x86-64 ALU/div instructions implicitly zero-extend [31:0] -> [63:32]. */
    return w == 4 && air_int_width(p->type) == 32;
    case AIR_X64_V128_MOVEMASK :
    return w >= 2;
    case AIR_X64_V256_MOVEMASK :
    return w >= 4;
    case AIR_AND :
    if (w == 4 && air_int_width(p->type) == 32) return 1;
    return (p->a < f->nv && f->v[p->a].op == AIR_IMM && f->v[p->a].imm <= mask)
        ||
    (p->b < f->nv && f->v[p->b].op == AIR_IMM && f->v[p->b].imm <= mask);
    case AIR_SHR :
    if (air_int_width(p->type) == 32)
    return w == 4 && p->b < f->nv && f->v[p->b].op == AIR_IMM &&
    (f->v[p->b].imm & 31u) != 0;
    return air_int_width(p->type) == 64 && p->b < f->nv
        && f->v[p->b].op == AIR_IMM &&
    f->v[p->b].imm >= 64u -(unsigned)w * 8u && f->v[p->b].imm < 64u;
    default :
    return 0;
  }
}

static inline int x64_val_already_sext(const AirFunction *f, unsigned id, int w) {
  id = x64_peel_ext_copies(f,id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  uint64_t smax = (UINT64_C(1) << ((unsigned)w * 8u - 1u)) - 1u;
  switch (p->op) {
    case AIR_LOAD : {
      unsigned lw = (unsigned)p->aux & 15u;
      if ((unsigned)p->aux & 32u) return 0;
      if ((unsigned)p->aux & 16u) return lw > 0 && lw <= (unsigned)w;
      return lw > 0 && lw < (unsigned)w;
    }
    case AIR_COPY :
    return w == 4 && air_int_width(p->type) == 64 &&
    p->a < f->nv && f->v[p->a].type == AIR_I32;
    case AIR_SEXT :
    return p->aux > 0 && p->aux <= w;
    case AIR_ZEXT :
    return p->aux > 0 && p->aux < w;
    case AIR_ICMP : case AIR_FCMP : case AIR_ZERO : return 1;
    case AIR_WORD_BUILTIN :
    return air_word_builtin_is(p,AIR_WORD_OP_CTZ)||air_word_builtin_is(p,AIR_WORD_OP_BSR);
    case AIR_IMM :
    if (p->symbol_kind) return 0;
    if (air_int_width(p->type) == 32) return (uint32_t)p->imm <= smax;
    return (int64_t)p->imm >= -(int64_t)(smax + 1u)
        && (int64_t)p->imm <= (int64_t)smax;
    case AIR_ADD : case AIR_MUL :
    /* Native 32-bit ADD/MUL implicitly zero-extends [31:0] -> [63:32]. When the
     * bounded nonnegative ceiling is provably < 2^31, the hardware zero-extension
     * already equals the 64-bit sign extension, eliminating redundant movsxd. */
    return w == 4 && air_int_width(p->type) == 32 &&
    air_local_s32_ceiling(f, p, 4) < (UINT64_C(1) << 31);
    case AIR_AND :
    return (p->a < f->nv && f->v[p->a].op == AIR_IMM && f->v[p->a].imm <= smax)
        ||
    (p->b < f->nv && f->v[p->b].op == AIR_IMM && f->v[p->b].imm <= smax);
    case AIR_SAR :
    return air_int_width(p->type) == 64 && p->b < f->nv
        && f->v[p->b].op == AIR_IMM &&
    f->v[p->b].imm >= 64u -(unsigned)w * 8u && f->v[p->b].imm < 64u;
    case AIR_SHR :
    return air_int_width(p->type) == 64 && p->b < f->nv
        && f->v[p->b].op == AIR_IMM &&
    f->v[p->b].imm > 64u -(unsigned)w * 8u && f->v[p->b].imm < 64u;
    default :
    return 0;
  }
}

static inline int x64_value_nonneg_u64(const AirFunction *f, unsigned id) {
  for (unsigned n = 0; n < 8 && id < f->nv; n++) {
    const AirValue *p = &f->v[id];
    if (p->op == AIR_COPY) {
      if (p->a >= id || air_int_width(p->type) != air_int_width(f->v[p->a].type))
      return 0;
      id = p->a;
      continue;
    }
    if (x64_val_already_zext(f, id, 4)) return 1;
    switch (p->op) {
      case AIR_IMM :
      return !p->symbol_kind && (p->imm >> 63) == 0;
      case AIR_AND :
      return (p->a < f->nv && f->v[p->a].op == AIR_IMM &&
              !f->v[p->a].symbol_kind && (f->v[p->a].imm >> 63) == 0) ||
      (p->b < f->nv && f->v[p->b].op == AIR_IMM &&
          !f->v[p->b].symbol_kind && (f->v[p->b].imm >> 63) == 0);
      case AIR_SHR :
      return p->b < f->nv && f->v[p->b].op == AIR_IMM &&
      !f->v[p->b].symbol_kind &&
      f->v[p->b].imm >= 1u && f->v[p->b].imm < 64u;
      case AIR_SAR :
      return p->b < f->nv && f->v[p->b].op == AIR_IMM &&
      !f->v[p->b].symbol_kind &&
      f->v[p->b].imm >= 1u && f->v[p->b].imm < 64u &&
      p->a < id && x64_value_nonneg_u64(f, p->a);
      case AIR_ZEXT :
      return p->aux > 0 && p->aux < 8;
      default :
      return 0;
    }
  }
  return 0;
}

static inline int x64_cmp_matches_flags(const AirFunction *f, const AirValue *cv,
                                        int zf_val, unsigned *cc_out) {
  if (zf_val < 0 || cv->op != AIR_ICMP) return 0;
  unsigned zw = air_int_width(f->v[zf_val].type);
  if (!zw || zw != air_int_width(f->v[cv->a].type)) return 0;
  uint64_t mask = air_width_mask(zw);
  int lhs_zf = (cv->a == (unsigned)zf_val && cv->b < f->nv &&
                f->v[cv->b].op == AIR_IMM && !f->v[cv->b].symbol_kind &&
                (f->v[cv->b].imm & mask) == 0);
  int rhs_zf = !lhs_zf && (cv->b == (unsigned)zf_val && cv->a < f->nv &&
                           f->v[cv->a].op == AIR_IMM && !f->v[cv->a].symbol_kind
                           &&
                           (f->v[cv->a].imm & mask) == 0);
  if (!lhs_zf && !rhs_zf) return 0;
  AirCc cc = (AirCc)cv->aux;
  if (cc == AIR_CC_EQ) {
    if (cc_out) *cc_out = 0x4u;
    return 1;
  }
  if (cc == AIR_CC_NE) {
    if (cc_out) *cc_out = 0x5u;
    return 1;
  }
  /* After any ZF+SF-setting op (add/sub/inc/dec/and/or/xor/neg), SF is the
   * exact sign bit of the post-op result (even on signed overflow):
   * result <s 0 iff SF==1 (js = 0x8), result >=s 0 iff SF==0 (jns = 0x9). */
  if ((lhs_zf && cc == AIR_CC_SLT) || (rhs_zf && cc == AIR_CC_SGT)) {
    if (cc_out) *cc_out = 0x8u; /* js */
    return 1;
  }
  if ((lhs_zf && cc == AIR_CC_SGE) || (rhs_zf && cc == AIR_CC_SLE)) {
    if (cc_out) *cc_out = 0x9u; /* jns */
    return 1;
  }
  return 0;
}

static inline int x64_cmp_matches_zf(const AirFunction *f, const AirValue *cv, int zf_val) {
  if (zf_val < 0 || cv->op != AIR_ICMP ||
      (cv->aux != AIR_CC_EQ && cv->aux != AIR_CC_NE))
  return 0;
  return x64_cmp_matches_flags(f, cv, zf_val, NULL);
}

/* Return 1 if x64_edge_emit(blk_idx) preserves EFLAGS (only X64_RA_CONST==0
 * emits `xor`, which clobbers flags; all mov/load/store/nonzero-imm preserve). */
static inline int x64_edge_preserves_flags(const X64Layout *l, unsigned blk_idx) {
  const X64RaBinding *r = l->holes ? l->holes->residency : NULL;
  if (!r || !r->index || !r->index[blk_idx]) return 1;
  unsigned first = r->index[blk_idx] - 1u, n = r->length[blk_idx];
  if (first > r->used || n > r->used - first) return 0;
  for (unsigned j = 0; j < n; j++) {
    X64RaPlace a = r->steps[first + j].src;
    if (a.kind == X64_RA_CONST && a.id == 0) return 0;
  }
  return 1;
}
