/* Backward, may-live slot dataflow. Raw SSA temporaries have no CFG edges;
 * VSET and VGET are the definitions/uses that matter across blocks. A slot
 * keeps a stable home on EVERY edge; sharing does not cause edge moves. */
#pragma once
#include "cfg_phi_operands.h"
#include "x64_region_freq.h"

/* Callers exclude V128 slots, which require two aligned words. */
static void x64_compact_scalar_slots(const AirFunction *f, AirAllocation *a) {
  unsigned slots = 0;
  for (unsigned v = 0; v < f->nvars; v++)
    if (a->var_slot[v] >= 0) a->var_slot[v] = (int)slots++;
  a->var_slots = slots;
}

/* Color previously spilled scalar slots into holes in another slot's
 * existing callee-saved GPR. No new registers, frame observers or implicit
 * clobbers: do nothing unless all edges are explicit and this is the normal
 * SysV scalar path. Return -1 if the live-block proof is unavailable. */
static int x64_share_var_holes(const AirFunction *f, AirAllocation *a, uint64_t *active) {
  if (!f->nvars || f->nvars>64 || !f->nb || f->nb>64 || f->nv>32768) return -1;
  /* The compact slot renumbering below uses one word per scalar. */
  for (unsigned v = 0; v < f->nvars; v++)
    if (f->vars[v].type == AIR_SVEC) return -1;
  uint64_t use[64]={0},def[64]={0},in[64]={0},out[64]={0},succ[64]={0},bad[64]={0};
  uint64_t seen=0,pref[64]={0};
  for(unsigned k=0;k<f->nb;k++) {
    if(!air_cfg_successors(f,k,&succ[k])) return -1;
    for(unsigned i=f->block[k].start;i<f->block[k].end;i++) {
      const AirValue *v=&f->v[i];
      if(v->op!=AIR_VSET && v->op!=AIR_VGET) continue;
      if(v->imm>=f->nvars || v->aux) return -1;
      uint64_t bit=UINT64_C(1)<<v->imm;
      seen |= bit;
      if(v->op==AIR_VSET) {
        def[k]|=bit;
        const AirValue *src=&f->v[v->a];
        if(src->op==AIR_VGET && src->imm<f->nvars &&
           f->vars[src->imm].type==f->vars[v->imm].type &&
           src->type==f->vars[v->imm].type) {
          pref[v->imm]|=UINT64_C(1)<<src->imm; pref[src->imm]|=bit;
        }
      } else if(!(def[k]&bit)) use[k]|=bit;
    }
  }
  for(unsigned pass=0;;pass++) {
    if(pass>f->nb) return -1;
    int changed=0;
    for(unsigned k=f->nb;k--;) {
      uint64_t o=0;
      for(uint64_t e=succ[k];e;e&=e-1) o|=in[__builtin_ctzll(e)];
      uint64_t n=use[k] | (o & ~def[k]);
      changed|=o!=out[k] || n!=in[k]; in[k]=n; out[k]=o;
    }
    if(!changed) break;
  }
  if(in[0]) return -1; /* no implicit or externally supplied initial slots */
  for(unsigned k=0;k<f->nb;k++) {
    if (active) active[k] = in[k] | out[k] | def[k];
    uint64_t live=out[k];
    for(unsigned i=f->block[k].end;i-- > f->block[k].start;) {
      const AirValue *v=&f->v[i];
      if(v->op!=AIR_VSET && v->op!=AIR_VGET) continue;
      unsigned d=(unsigned)v->imm; uint64_t bit=UINT64_C(1)<<d;
      if(v->op==AIR_VGET) {live|=bit; continue;}
      /* Even a dead write executes. Never let it overwrite another live slot. */
      live &= ~bit; bad[d]|=live;
      for(uint64_t w=live;w;w&=w-1) bad[__builtin_ctzll(w)]|=bit;
    }
  }
  uint64_t owns[16]={0};
  for(unsigned v=0;v<f->nvars;v++) {
    int r=a->var_reg[v];
    if(r>=0 && !air_is_float_type(f->vars[v].type) && (a->saved_gprs & (1u<<r)))
      owns[r]|=UINT64_C(1)<<v;
  }
  /* A checked join names real reaching VSETs, not the predecessor's
   * condition/result. Prefer an actual typed input slot where present.
   * Cap expensive CFG queries; failed queries simply give no preference. */
  uint64_t edge_pref[64]={0};
  if(f->nb<=16 && f->nv<=256 && a->var_slots) {
    unsigned budget=4;
    for(unsigned k=1;k<f->nb && budget;k++) {
      unsigned npred=0;
      for(unsigned j=0;j<f->nb;j++) npred+=!!(succ[j]&(UINT64_C(1)<<k));
      if(npred<2) continue;
      for(unsigned i=f->block[k].start;i<f->block[k].end && budget;i++) {
        const AirValue *v=&f->v[i];
        if(v->op!=AIR_VGET || a->var_slot[v->imm]<0) continue;
        AirCfgPhiOperands p; --budget;
        if(!air_cfg_query_phi_operands(f,k,i,&p) || p.type!=f->vars[p.slot].type) continue;
        for(unsigned j=0;j<p.count;j++) {
          const AirValue *src=&f->v[p.operands[j].value];
          if(src->op==AIR_VGET && src->imm<f->nvars && src->type==p.type &&
             f->vars[src->imm].type==p.type)
            edge_pref[p.slot]|=UINT64_C(1)<<src->imm;
        }
      }
    }
  }
  unsigned gained=0;
  for(unsigned v=0;v<f->nvars;v++) {
    if(a->var_slot[v]<0 || !(seen & (UINT64_C(1)<<v)) || air_is_float_type(f->vars[v].type)) continue;
    int best=-1,score=-1;
    for(int r=0;r<16;r++) {
      if(!owns[r] || (owns[r]&bad[v])) continue;
      int q=(owns[r]&edge_pref[v])?2:!!(owns[r]&pref[v]);
      if(q>score) {best=r;score=q;} /* never override interference */
    }
    if(best>=0) {owns[best]|=UINT64_C(1)<<v; a->var_reg[v]=best; a->var_slot[v]=-1; gained++;}
  }
  if (gained) x64_compact_scalar_slots(f, a);
  return gained;
}

/* Multi-word callee-saved GPR hole sharing for larger functions (up to 256
 * vars, 512 blocks, 65536 values). Colors hottest spilled scalar AirVars first
 * into already-saved callee-saved GPRs whose live ranges are 100% disjoint. */
static int x64_share_var_holes_wide(const AirFunction *f, AirAllocation *a) {
  if (!f || !a || !a->var_slots || !f->nvars || f->nvars > 256 || !f->nb ||
      f->nb > 512 || f->nv > 65536 || f->nasms || f->has_setjmp ||
      f->x64_gnu_setjmp || f->is_vararg)
    return 0;
  for (unsigned v = 0; v < f->nvars; v++)
    if (f->vars[v].type == AIR_SVEC) return 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) return 0;
  /* Require at least one already-saved callee-saved GPR hosting a scalar var. */
  unsigned nw = (f->nvars + 63u) / 64u;
  uint64_t owns[16][4];
  memset(owns, 0, sizeof owns);
  int have_owner = 0;
  for (unsigned v = 0; v < f->nvars; v++) {
    int r = a->var_reg[v];
    if (r >= 0 && r < 16 && !air_is_float_type(f->vars[v].type) &&
        (a->saved_gprs & (1u << (unsigned)r))) {
      owns[r][v >> 6] |= UINT64_C(1) << (v & 63u);
      have_owner = 1;
    }
  }
  if (!have_owner) return 0;

  size_t bwords = (size_t)f->nb * nw;
  uint64_t *use = (uint64_t *)calloc(bwords, sizeof *use);
  uint64_t *def = (uint64_t *)calloc(bwords, sizeof *def);
  uint64_t *in = (uint64_t *)calloc(bwords, sizeof *in);
  uint64_t *out = (uint64_t *)calloc(bwords, sizeof *out);
  uint64_t *bad = (uint64_t *)calloc((size_t)f->nvars * nw, sizeof *bad);
  uint32_t *weight = (uint32_t *)calloc(f->nvars, sizeof *weight);
  uint8_t *depth = f->block_counts ? NULL : x64_loop_depths(f);
  if (!use || !def || !in || !out || !bad || !weight || (!depth && !f->block_counts)) {
    free(use); free(def); free(in); free(out); free(bad); free(weight); free(depth);
    return 0;
  }
  uint64_t seen[4] = {0, 0, 0, 0};
  int valid = 1;
  for (unsigned k = 0; k < f->nb && valid; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI) { valid = 0; break; }
    uint32_t bw = x64_home_weight(f, k, depth);
    uint64_t *uk = use + (size_t)k * nw;
    uint64_t *dk = def + (size_t)k * nw;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET && v->op != AIR_VGET) continue;
      if (v->imm >= f->nvars || v->aux) { valid = 0; break; }
      unsigned vi = (unsigned)v->imm;
      uint64_t bit = UINT64_C(1) << (vi & 63u);
      seen[vi >> 6] |= bit;
      weight[vi] = air_pgo_add_sat(weight[vi], bw);
      if (v->op == AIR_VSET) dk[vi >> 6] |= bit;
      else if (!(dk[vi >> 6] & bit)) uk[vi >> 6] |= bit;
    }
  }
  if (valid) {
    int changed = 1;
    unsigned pass = 0;
    while (changed && pass++ <= f->nb + 8u) {
      changed = 0;
      for (unsigned kr = f->nb; kr > 0; kr--) {
        unsigned k = kr - 1u;
        const AirBlock *b = &f->block[k];
        uint64_t ot[4] = {0, 0, 0, 0};
        if (b->exit == AIR_NEXT) {
          if (k + 1u < f->nb) {
            const uint64_t *si = in + (size_t)(k + 1u) * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
        } else if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
          if (b->target < f->nb) {
            const uint64_t *si = in + (size_t)b->target * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
          if (b->exit == AIR_JNZ && k + 1u < f->nb) {
            const uint64_t *si = in + (size_t)(k + 1u) * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
        } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
          const AirSwitch *sw = &f->switches[b->target];
          if (sw->default_block < f->nb) {
            const uint64_t *si = in + (size_t)sw->default_block * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
          for (unsigned ci = 0; ci < sw->count; ci++) {
            unsigned tgt = f->switch_cases[sw->start + ci].block;
            if (tgt < f->nb) {
              const uint64_t *si = in + (size_t)tgt * nw;
              for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
            }
          }
        }
        uint64_t *ok = out + (size_t)k * nw;
        uint64_t *ik = in + (size_t)k * nw;
        const uint64_t *uk = use + (size_t)k * nw;
        const uint64_t *dk = def + (size_t)k * nw;
        for (unsigned wi = 0; wi < nw; wi++) {
          uint64_t nin = uk[wi] | (ot[wi] & ~dk[wi]);
          if (ok[wi] != ot[wi] || ik[wi] != nin) changed = 1;
          ok[wi] = ot[wi];
          ik[wi] = nin;
        }
      }
    }
    if (changed) valid = 0;
  }

  unsigned gained = 0;
  if (valid) {
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      uint64_t live[4] = {0, 0, 0, 0};
      const uint64_t *ok = out + (size_t)k * nw;
      for (unsigned wi = 0; wi < nw; wi++) live[wi] = ok[wi];
      for (unsigned i = b->end; i-- > b->start;) {
        const AirValue *v = &f->v[i];
        if (v->op != AIR_VSET && v->op != AIR_VGET) continue;
        unsigned d = (unsigned)v->imm;
        uint64_t bit = UINT64_C(1) << (d & 63u);
        if (v->op == AIR_VGET) { live[d >> 6] |= bit; continue; }
        live[d >> 6] &= ~bit;
        uint64_t *bd = bad + (size_t)d * nw;
        for (unsigned wi = 0; wi < nw; wi++) {
          uint64_t m = live[wi];
          bd[wi] |= m;
          while (m) {
            unsigned u = (wi << 6) + (unsigned)__builtin_ctzll(m);
            m &= m - 1ULL;
            bad[(size_t)u * nw + (d >> 6)] |= bit;
          }
        }
      }
      /* Pairwise interference among all vars simultaneously live at block entry. */
      for (unsigned wi = 0; wi < nw; wi++) {
        uint64_t m = live[wi];
        while (m) {
          unsigned u = (wi << 6) + (unsigned)__builtin_ctzll(m);
          m &= m - 1ULL;
          uint64_t *bu = bad + (size_t)u * nw;
          for (unsigned wj = 0; wj < nw; wj++) bu[wj] |= live[wj];
        }
      }
    }
    for (unsigned u = 0; u < f->nvars; u++)
      bad[(size_t)u * nw + (u >> 6)] &= ~(UINT64_C(1) << (u & 63u));

    /* Color hottest spilled scalar AirVars first. */
    for (unsigned step = 0; step < f->nvars; step++) {
      unsigned best_v = f->nvars;
      uint32_t best_w = 0;
      for (unsigned v = 0; v < f->nvars; v++) {
        uint64_t bit = UINT64_C(1) << (v & 63u);
        if (a->var_slot[v] < 0 || !(seen[v >> 6] & bit) ||
            (in[v >> 6] & bit) ||
            air_is_float_type(f->vars[v].type) || !weight[v])
          continue;
        if (weight[v] > best_w) { best_w = weight[v]; best_v = v; }
      }
      if (best_v == f->nvars) break;
      weight[best_v] = 0;
      const uint64_t *bv = bad + (size_t)best_v * nw;
      for (int r = 0; r < 16; r++) {
        int has = 0, clash = 0;
        for (unsigned wi = 0; wi < nw; wi++) {
          if (owns[r][wi]) has = 1;
          if (owns[r][wi] & bv[wi]) { clash = 1; break; }
        }
        if (has && !clash) {
          owns[r][best_v >> 6] |= UINT64_C(1) << (best_v & 63u);
          a->var_reg[best_v] = r;
          a->var_slot[best_v] = -1;
          gained++;
          break;
        }
      }
    }
    if (gained) x64_compact_scalar_slots(f, a);
  }

  free(use); free(def); free(in); free(out); free(bad); free(weight); free(depth);
  return (int)gained;
}

/* A loop slot can occupy a volatile register in blocks where the
 * completed scan left it idle. Require the register to be free throughout
 * every block touching the slot or carrying it live. Calls exclude the
 * entire block, even when the slot dies before argument setup. */
/* True when emitting block k may clobber L->tmp2 (r10). Used to safely lend
 * L->tmp2 to loop-home AirVars whose live ranges avoid every such block. */
static int x64_block_clobbers_tmp2(const AirFunction *f, const AirAllocation *a,
                                   const X64Layout *L, unsigned k) {
  const AirBlock *b = &f->block[k];
  if (b->exit == AIR_SWITCH || b->exit == AIR_JMPI ||
      (b->exit == AIR_RET && f->sysv_ret_abi))
    return 1;
  for (unsigned i = b->start; i < b->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->type == AIR_SVEC) return 1;
    switch (v->op) {
    case AIR_CALL: case AIR_BOUNDS_CHECK: case AIR_RAW_ASM:
    case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
    case AIR_SELECT: case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS:
    case AIR_MEMCPY_SMALL: case AIR_MEMCMP_SMALL: case AIR_MEMCHR:
    case AIR_SYSV_VA_START:
    case AIR_V128_LOAD: case AIR_V128_STORE: case AIR_V128_LANE_RR:
    case AIR_V128_SPLAT_RR: case AIR_V256_FMADD_RR: case AIR_VEC_CMP_MASK:
    case AIR_SVEC_REDUCE: case AIR_V128_BIN_MEM: case AIR_V128_LANE_MEM:
    case AIR_V256_LANE_MEM: case AIR_V128_FMA_ACCUM_MEM: case AIR_X64_V128_MOVNTDQ:
      return 1;
    case AIR_SUB:
      if (a->last[i] && a->reg[i] >= 0 && v->b < f->nv) {
        int rb, sb;
        air_home_at(a, v->b, i, &rb, &sb);
        if (rb == a->reg[i]) return 1;
      }
      break;
    default:
      break;
    }
    if (L && L->n_addr_plans && a->last[i]) {
      const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
      if (ap && ap->index != X64_ADDR_NONE) {
        if (ap->index >= f->nv) return 1;
        int ri, si;
        air_home_at(a, ap->index, i, &ri, &si);
        if (ri < 0) return 1;
      }
    }
  }
  return 0;
}

static unsigned x64_loop_homes_ex(const AirFunction *f, AirAllocation *a,
                                   const X64Layout *L,
                                   const uint64_t *active, unsigned available,
                                   int allow_invariant) {
  AirCfg cfg;
  if (!available || !a->var_slots || f->nvars > 64 ||
      !air_cfg_analyze(f, &cfg) || !cfg.headers)
    return 0;
  uint64_t updated = 0;
  unsigned legal[64], score[64] = {0}, reads[64] = {0};
  for (unsigned v = 0; v < f->nvars; v++) legal[v] = available;
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned busy = 0, depth = 0;
    for (uint64_t h = cfg.headers; h;)
      depth += !!(cfg.members[air_cfg_take(&h)] & air_cfg_bit(k));
    unsigned weight = f->block_counts ? f->block_counts[k] :
        1u << (depth > 3 ? 3 : depth);
    for (unsigned i = f->block[k].start; i < f->block[k].end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_CALL) busy |= x64_call_clob_mask(f, i, 0, 0) & available;
      if (depth && v->op == AIR_VSET && a->last[i]) updated |= UINT64_C(1) << v->imm;
      if (depth && v->op == AIR_VGET && a->last[i] && weight) {
        reads[v->imm]++;
        score[v->imm] = air_pgo_add_sat(score[v->imm], weight);
      }
      if (air_is_xmm_type(v->type)) continue;
      for (unsigned j = a->seg_off[i]; j < a->seg_off[i+1]; j++) {
        int r = a->segments[j].reg;
        if (r >= 0) busy |= 1u << r;
      }
    }
    if (L && (available & (1u << L->tmp2)) && x64_block_clobbers_tmp2(f, a, L, k))
      busy |= 1u << L->tmp2;
    for (uint64_t slots = active[k]; slots;)
      legal[air_cfg_take(&slots)] &= ~busy;
  }
  /* Focus on updates with at least two static loop reads by default. When
   * profile-weighted regional splitting is enabled, also promote hot
   * loop-invariant spilled AirVars into idle volatile registers. */
  unsigned picked = 0;
  for (;;) {
    int best = -1;
    for (unsigned v = 0; v < f->nvars; v++) {
      if (!(legal[v] & ~picked) || a->var_slot[v] < 0 ||
          air_is_xmm_type(f->vars[v].type))
        continue;
      if (!allow_invariant &&
          (!(updated & (UINT64_C(1) << v)) || reads[v] < 2))
        continue;
      if (allow_invariant && (!reads[v] || score[v] < 2u))
        continue;
      if (best < 0 || score[v] > score[best]) best = (int)v;
    }
    if (best < 0) break;
    int r = __builtin_ctz(legal[best] & ~picked);
    picked |= 1u << r;
    a->var_reg[best] = r;
    a->var_slot[best] = -1;
  }
  if (picked) x64_compact_scalar_slots(f, a);
  return picked;
}

/* Wide loop-home promotion (up to 256 AirVars / 512 blocks, optional region[]).
 * Promotes spilled loop-updated scalar AirVars into volatile GPRs that the
 * completed global scan left idle across every block where the slot is live.
 * Non-region blocks conservatively clobber all volatile GPRs so mixed functions
 * stay sound under the fallback per-block scan. */
static inline unsigned x64_loop_homes(const AirFunction *f, AirAllocation *a,
                                      const uint64_t *active, unsigned available) {
  return x64_loop_homes_ex(f, a, NULL, active, available, 0);
}

static unsigned x64_loop_homes_wide(const AirFunction *f, AirAllocation *a,
                                    const X64Layout *L,
                                    const unsigned char *region,
                                    unsigned available, int allow_invariant) {
  if (!available || !a->var_slots || !f->nvars || f->nvars > 256 ||
      !f->nb || f->nb > 512 || !a->seg_off || !a->segments)
    return 0;
  unsigned nw = (f->nvars + 63u) / 64u;
  size_t bwords = (size_t)f->nb * nw;
  uint64_t *use = (uint64_t *)calloc(bwords, sizeof *use);
  uint64_t *def = (uint64_t *)calloc(bwords, sizeof *def);
  uint64_t *in = (uint64_t *)calloc(bwords, sizeof *in);
  uint64_t *out = (uint64_t *)calloc(bwords, sizeof *out);
  uint8_t *depths = x64_loop_depths(f);
  unsigned *legal = (unsigned *)malloc(f->nvars * sizeof *legal);
  unsigned *score = (unsigned *)calloc(f->nvars, sizeof *score);
  unsigned *reads = (unsigned *)calloc(f->nvars, sizeof *reads);
  unsigned *act_blocks = (unsigned *)calloc(f->nvars, sizeof *act_blocks);
  if (!use || !def || !in || !out || !depths || !legal || !score || !reads || !act_blocks) {
    free(use); free(def); free(in); free(out);
    free(depths); free(legal); free(score); free(reads); free(act_blocks);
    return 0;
  }
  int valid = 1;
  for (unsigned k = 0; k < f->nb && valid; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI) { valid = 0; break; }
    uint64_t *uk = use + (size_t)k * nw;
    uint64_t *dk = def + (size_t)k * nw;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_VSET && v->op != AIR_VGET) continue;
      if (v->imm >= f->nvars || v->aux) { valid = 0; break; }
      unsigned vi = (unsigned)v->imm;
      uint64_t bit = UINT64_C(1) << (vi & 63u);
      if (v->op == AIR_VSET) dk[vi >> 6] |= bit;
      else if (!(dk[vi >> 6] & bit)) uk[vi >> 6] |= bit;
    }
  }
  if (valid) {
    int changed = 1;
    unsigned pass = 0;
    while (changed && pass++ <= f->nb + 8u) {
      changed = 0;
      for (unsigned kr = f->nb; kr > 0; kr--) {
        unsigned k = kr - 1u;
        const AirBlock *b = &f->block[k];
        uint64_t ot[4] = {0, 0, 0, 0};
        if (b->exit == AIR_NEXT) {
          if (k + 1u < f->nb) {
            const uint64_t *si = in + (size_t)(k + 1u) * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
        } else if (b->exit == AIR_JMP || b->exit == AIR_JNZ) {
          if (b->target < f->nb) {
            const uint64_t *si = in + (size_t)b->target * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
          if (b->exit == AIR_JNZ && k + 1u < f->nb) {
            const uint64_t *si = in + (size_t)(k + 1u) * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
        } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
          const AirSwitch *sw = &f->switches[b->target];
          if (sw->default_block < f->nb) {
            const uint64_t *si = in + (size_t)sw->default_block * nw;
            for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
          }
          for (unsigned ci = 0; ci < sw->count; ci++) {
            unsigned tgt = f->switch_cases[sw->start + ci].block;
            if (tgt < f->nb) {
              const uint64_t *si = in + (size_t)tgt * nw;
              for (unsigned wi = 0; wi < nw; wi++) ot[wi] |= si[wi];
            }
          }
        }
        uint64_t *ok = out + (size_t)k * nw;
        uint64_t *ik = in + (size_t)k * nw;
        const uint64_t *uk = use + (size_t)k * nw;
        const uint64_t *dk = def + (size_t)k * nw;
        for (unsigned wi = 0; wi < nw; wi++) {
          uint64_t nin = uk[wi] | (ot[wi] & ~dk[wi]);
          if (ok[wi] != ot[wi] || ik[wi] != nin) changed = 1;
          ok[wi] = ot[wi];
          ik[wi] = nin;
        }
      }
    }
    if (changed) valid = 0;
  }

  unsigned picked = 0;
  if (valid) {
    uint64_t updated[4] = {0, 0, 0, 0};
    for (unsigned v = 0; v < f->nvars; v++) legal[v] = available;
    for (unsigned k = 0; k < f->nb; k++) {
      unsigned depth = depths[k];
      unsigned weight = f->block_counts ? f->block_counts[k]
                        : (1u << (depth > 3 ? 3 : depth));
      unsigned busy = 0;
      if (region && !region[k]) {
        busy = available;
      } else {
        for (unsigned i = f->block[k].start; i < f->block[k].end; i++) {
          const AirValue *v = &f->v[i];
          if (v->op == AIR_CALL)
            busy |= x64_call_clob_mask(f, i, 0, 0) & available;
          else if (v->op == AIR_MEMCHR ||
              v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
              v->op == AIR_BOUNDS_CHECK)
            busy = available;
          if (depth && v->op == AIR_VSET && a->last[i])
            updated[v->imm >> 6] |= UINT64_C(1) << (v->imm & 63u);
          if (depth && v->op == AIR_VGET && a->last[i] && weight) {
            reads[v->imm]++;
            score[v->imm] = air_pgo_add_sat(score[v->imm], weight);
          }
          if (air_is_xmm_type(v->type)) continue;
          for (unsigned j = a->seg_off[i]; j < a->seg_off[i + 1u]; j++) {
            int r = a->segments[j].reg;
            if (r >= 0) busy |= 1u << (unsigned)r;
          }
        }
        if (L && (available & (1u << L->tmp2)) && x64_block_clobbers_tmp2(f, a, L, k))
          busy |= 1u << L->tmp2;
      }
      {
        const uint64_t *ik = in + (size_t)k * nw;
        const uint64_t *ok = out + (size_t)k * nw;
        const uint64_t *uk = use + (size_t)k * nw;
        const uint64_t *dk = def + (size_t)k * nw;
        for (unsigned wi = 0; wi < nw; wi++) {
          uint64_t act = ik[wi] | ok[wi] | uk[wi] | dk[wi];
          while (act) {
            unsigned v = (wi << 6) + (unsigned)__builtin_ctzll(act);
            act &= act - 1ULL;
            act_blocks[v]++;
            if (busy) legal[v] &= ~busy;
          }
        }
      }
    }
    for (;;) {
      int best = -1;
      for (unsigned v = 0; v < f->nvars; v++) {
        uint64_t bit = UINT64_C(1) << (v & 63u);
        if ((in[v >> 6] & bit) || !(legal[v] & ~picked) ||
            a->var_slot[v] < 0 || air_is_xmm_type(f->vars[v].type))
          continue;
        if (!allow_invariant &&
            (!(updated[v >> 6] & bit) || (reads[v] < 2 && !(reads[v] == 1 && act_blocks[v] <= 4))))
          continue;
        if (allow_invariant && (!reads[v] || score[v] < 2u))
          continue;
        if (best < 0 || score[v] > score[best]) best = (int)v;
      }
      if (best < 0) break;
      int r = __builtin_ctz(legal[best] & ~picked);
      picked |= 1u << (unsigned)r;
      a->var_reg[best] = r;
      a->var_slot[best] = -1;
    }
    if (picked) x64_compact_scalar_slots(f, a);
  }
  free(use); free(def); free(in); free(out);
  free(depths); free(legal); free(score); free(reads); free(act_blocks);
  return picked;
}

/* A predecessor's last operation writes a scalar slot; the join's first
 * operation is its only read. On these two unconditional edges we can
 * perform the moves straight into the join temporary's allocated GPR:
 * no memory transport, new register reservation, critical-edge surgery,
 * or parallel-copy cycle. Do not extrapolate this proof to general PHIs. */
static void x64_plan_join_moves(const AirFunction *f,const AirAllocation *a,X64Layout *l) {
  if(f->nb<4 || f->nb>16 || f->nvars>64 || f->nv>256 || !f->nvars ||
     !a->seg_off || a->nmoves || l->registered_frame_slots || f->x64_cfi || f->x64_debug) return;
  for(unsigned i=f->block[0].end;i<f->nv;i++) if(f->v[i].op==AIR_ARG) return;
  unsigned budget=4;
  for(unsigned k=1;k<f->nb && budget;k++) {
    const AirBlock *join=&f->block[k];
    if(join->start==join->end) continue;
    unsigned read=join->start;
    const AirValue *v=&f->v[read];
    if(v->op!=AIR_VGET || v->aux || !a->last[read] || air_int_width(v->type)!=64 ||
       v->type!=f->vars[v->imm].type || a->seg_off[read+1]-a->seg_off[read]!=1) continue;
    int r=a->reg[read];if(r<0 || r==a->var_reg[v->imm])continue;
    int ok=1;
    for(unsigned j=0;j<f->nvars;j++)
      if(!air_is_float_type(f->vars[j].type) && a->var_reg[j]==r) ok=0;
    if(!ok) continue;
    unsigned nr=0,nw=0;
    for(unsigned i=0;i<f->nv;i++) if(f->v[i].imm==v->imm) {
      nr+=f->v[i].op==AIR_VGET; nw+=f->v[i].op==AIR_VSET;
    }
    if(nr!=1||nw!=2)continue;
    unsigned preds=0;
    for(unsigned j=0;j<f->nb;j++){uint64_t succ=0;
      if(!air_cfg_successors(f,j,&succ))return;
      if(succ&(UINT64_C(1)<<k))preds++;
    }
    if(preds!=2)continue;
    AirCfgPhiOperands p;--budget;
    if(!air_cfg_query_phi_operands(f,k,read,&p) || p.count!=2 || p.cyclic_graph)continue;
    for(unsigned j=0;j<2;j++) {
      const AirCfgPhiOperand *in=&p.operands[j];
      const AirBlock *b=&f->block[in->pred]; const AirValue *set=&f->v[in->definition];
      if(in->def_block!=in->pred || in->definition+1!=b->end || !a->last[in->definition] ||
         (b->exit!=AIR_NEXT && b->exit!=AIR_JMP) || set->op!=AIR_VSET ||
         set->aux || set->imm!=v->imm || f->v[set->a].type!=v->type)ok=0;
    }
    if(!ok) continue;
    l->phi_end_def[0]=p.operands[0].definition; l->phi_end_def[1]=p.operands[1].definition;
    l->phi_first_read=read;l->phi_reg=r;l->phi_moves=2;return;
  }
}

/* Reserve no temporary for an immutable view of an already reserved
 * register. Check the next physical write, including writes through a
 * different slot sharing the register. A snapshot needed past that write
 * must still participate in the ordinary sweep. */
static void x64_bind_slot_reads(const AirFunction *f, AirAllocation *a,
                              const X64Layout *l, unsigned leaf_reserved,
                              const unsigned char *region) {
  unsigned stable = a->saved_gprs | leaf_reserved;
  int regional_on = (f->x64_opt_flags & AIR_OPT_FEATURES)
      ? air_function_feature_enabled(f, AIR_OPT_FEATURE_REGIONAL_SPLIT)
      : (getenv("AIR_REGIONAL_SPLIT") && !strcmp(getenv("AIR_REGIONAL_SPLIT"), "1"));
  for (unsigned k = 0; k < f->nb; k++) {
    if (region && !region[k]) continue;
    const AirBlock *b = &f->block[k];
    unsigned write[2][16], call = UINT_MAX, div_pos = UINT_MAX, shift_pos = UINT_MAX;
    memset(write, 0xff, sizeof write);
    for (unsigned i = b->end; i-- > b->start;) {
      const AirValue *v = &f->v[i];
      int r, xmm = 0;
      if (v->op == AIR_CALL || v->op == AIR_BOUNDS_CHECK) call = i;
      else if (v->op == AIR_SDIV || v->op == AIR_UDIV || v->op == AIR_SMOD ||
               v->op == AIR_UMOD || v->op == AIR_UMULHI) div_pos = i;
      else if ((v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) &&
               v->b < f->nv && f->v[v->b].op != AIR_IMM) shift_pos = i;
      if (v->op == AIR_VSET || v->op == AIR_VGET) {
        AirType type = f->vars[v->imm].type;
        if (v->op == AIR_VGET && v->type != type) continue;
        xmm = !!air_is_xmm_type(type);
        r = a->var_reg[v->imm];
      } else if (v->op == AIR_STORE || v->op == AIR_LOAD) {
        if (v->op == AIR_LOAD && air_is_xmm_type(v->type)) continue;
        r = x64_promoted_frame_reg(f, l, v->a);
      } else continue;
      /* A phi can die at a VGET whose local snapshot outlives a call or
       * fixed-register barrier. Keep that snapshot in the ordinary split/spill
       * allocator whenever the physical home is not preserved across it. */
      if (r < 0 || (!xmm && !(stable & (1u << r)))) continue;
      if (v->op == AIR_VSET || v->op == AIR_STORE) {
        write[xmm][r] = i;
        continue;
      }
      if (!a->last[i] || a->last[i] > write[xmm][r]) continue;
      if ((xmm || (regional_on && !(a->saved_gprs & (1u << r)))) && a->last[i] > call) continue;
      if (regional_on && !xmm && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << r)) && a->last[i] > div_pos) continue;
      if (regional_on && !xmm && r == 1 && a->last[i] > shift_pos) continue;
      /* The second pass only binds new loop homes. A call or an
       * existing split needs its original transition plan. */
      if (a->seg_off) {
        if (xmm || !(leaf_reserved & (1u << r)) ||
            a->seg_off[i+1] - a->seg_off[i] != 1) continue;
        AirSegment *s = &a->segments[a->seg_off[i]];
        s->reg = r;
        s->spill = a->spill[i] = -1;
      } else if (a->spill[i] != -1) continue;
      a->reg[i] = r;
    }
  }
}

static int x64_hole_valid(const AirFunction *f, const AirAllocation *a, const X64Layout *l,
                          unsigned i, unsigned start, unsigned end, int reg);

static inline int x64_slot_result_op_ok(const AirFunction *f, const AirValue *v,
                                        const AirBlock *b, unsigned def,
                                        const X64Layout *l) {
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_NEG: case AIR_BNOT: case AIR_ZEXT: case AIR_SEXT: case AIR_COPY:
  case AIR_ZERO: case AIR_ARG: case AIR_CALL: case AIR_LOAD:
  case AIR_FRAME_ADDR: case AIR_DATA_ADDR: case AIR_SHORT_ADDR: case AIR_LADDR:
  case AIR_SELECT: case AIR_X64_ROR_IMM: case AIR_X64_TZCNT:
  case AIR_X64_BSR32: case AIR_X64_BSR64:
    return 1;
  case AIR_VGET:
    return !(l->phi_moves && def == l->phi_first_read);
  case AIR_ICMP:
    return !(b->exit == AIR_JNZ && def == b->result);
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
    return v->b < f->nv && f->v[v->b].op == AIR_IMM;
  default:
    return 0;
  }
}

/* Bind a GPR result that feeds AIR_VSET(vid, def) directly into vid's
 * dedicated register home r, eliminating `op/lea tmp; mov r, tmp` pairs.
 * Works for both local linear-scan and global/segmented allocations, and
 * allows def to remain live past VSET (e.g. `++p; *p`) whenever r is not
 * overwritten or clobbered during [def, last[def]). */
static inline void x64_bind_slot_results(const AirFunction *f, AirAllocation *a,
                                         const X64Layout *l, unsigned leaf_reserved) {
  if (f->nasms || l->classic_pop) return;
  unsigned stable = a->saved_gprs | leaf_reserved;
  if (!stable) return;
  for (unsigned k = 0; k < f->nb; k++) {
    if (a->block_flags && k < a->bcap && (a->block_flags[k] & AIR_BLK_VALID) &&
        !(a->block_flags[k] & AIR_BLK_HAS_VSET))
      continue;
    const AirBlock *b = &f->block[k];
    int has_edge = l->holes && l->holes->edge_plans && l->holes->edge_plans->by_block[k];
    for (unsigned i = b->start + 1; i < b->end; i++) {
      const AirValue *set = &f->v[i];
      if (set->op != AIR_VSET || !a->last[i] || set->aux) continue;
      if (l->phi_moves && (i == l->phi_end_def[0] || i == l->phi_end_def[1])) continue;
      unsigned vid = (unsigned)set->imm;
      if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type)) continue;
      int r = a->var_reg[vid];
      if (r < 0 || !(stable & (1u << (unsigned)r))) continue;

      unsigned def = set->a;
      if (def < b->start || def >= i) continue;
      const AirValue *v = &f->v[def];
      if (v->type != f->vars[vid].type || air_is_xmm_type(v->type)) continue;
      if (a->reg[def] == r) continue;
      unsigned end = a->last[def];
      if (end < i + 1 || a->spill[def] < -1) continue;
      if (has_edge && end > b->end) continue;
      if (!x64_slot_result_op_ok(f, v, b, def, l)) continue;

      if (a->seg_off) {
        if (a->seg_off[def + 1] - a->seg_off[def] != 1) continue;
        const AirSegment *sg = &a->segments[a->seg_off[def]];
        if (sg->start != def || sg->end != end) continue;
        if (a->move_off) {
          unsigned m_lo = a->move_off[def];
          unsigned m_hi = a->move_off[end < b->end ? end : b->end];
          int has_mv = 0;
          for (unsigned mi = m_lo; mi < m_hi; mi++)
            if (a->seg_moves[mi].value == def) { has_mv = 1; break; }
          if (has_mv) continue;
        }
      }

      /* 1. No earlier live value in r may survive past def (dying AT def is ok). */
      int ok = 1;
      for (unsigned u = b->start; u < def; u++) {
        if (a->last[u] <= def + 1 || a->spill[u] < -1) continue;
        if (air_is_xmm_type(f->v[u].type)) continue;
        /* air_home_at falls back to reg[u] when this particular value
         * has no segments, even if other values in the function do. */
        if (a->seg_off && a->seg_off[u] < a->seg_off[u+1]) {
          for (unsigned si = a->seg_off[u]; si < a->seg_off[u + 1]; si++) {
            const AirSegment *sg = &a->segments[si];
            if (sg->reg == r && sg->start < end && sg->end > def + 1) { ok = 0; break; }
          }
          if (!ok) break;
        } else if (a->reg[u] == r) {
          ok = 0;
          break;
        }
      }
      if (!ok) continue;

      /* 2. Check (def, clob_end) for conflicting reads/writes/clobbers of r. */
      unsigned clob_end = end <= b->end ? end : b->end;
      int cs = (a->saved_gprs & (1u << (unsigned)r)) != 0;
      for (unsigned j = def + 1; j < clob_end; j++) {
        if (j == i) continue;
        if (!a->last[j]) continue;
        const AirValue *w = &f->v[j];
        if (w->op == AIR_VGET) {
          if (j < i && w->imm < f->nvars && !air_is_xmm_type(f->vars[w->imm].type) &&
              a->var_reg[w->imm] == r) { ok = 0; break; }
        } else if (w->op == AIR_VSET) {
          if (w->imm < f->nvars && !air_is_xmm_type(f->vars[w->imm].type) &&
              a->var_reg[w->imm] == r) { ok = 0; break; }
        } else if (w->op == AIR_CALL || w->op == AIR_BOUNDS_CHECK || w->op == AIR_RAW_ASM) {
          if (w->op == AIR_RAW_ASM || !cs) {
            if (j < i || j + 1 < end || w->op != AIR_CALL) { ok = 0; break; }
          }
        } else if (w->op == AIR_SDIV || w->op == AIR_UDIV || w->op == AIR_SMOD ||
                   w->op == AIR_UMOD || w->op == AIR_UMULHI) {
          if ((AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)r)) &&
              (j < i || j + 1 < end)) { ok = 0; break; }
        } else if ((w->op == AIR_SHL || w->op == AIR_SHR || w->op == AIR_SAR) &&
                   w->b < f->nv && f->v[w->b].op != AIR_IMM) {
          if (r == 1 && (j < i || j + 1 < end)) { ok = 0; break; }
        }
        /* Another value in (def, clob_end) using r as its register home (except
         * post-VSET VGETs of the same register, which alias our new value). */
        if (a->spill[j] >= -1 && !air_is_xmm_type(w->type)) {
          int is_post_vget = j > i && w->op == AIR_VGET &&
              w->imm < f->nvars && !air_is_xmm_type(f->vars[w->imm].type) &&
              a->var_reg[w->imm] == r;
          if (!is_post_vget) {
            if (a->seg_off && a->seg_off[j] < a->seg_off[j+1]) {
              for (unsigned si = a->seg_off[j]; si < a->seg_off[j + 1]; si++)
                if (a->segments[si].reg == r) { ok = 0; break; }
              if (!ok) break;
            } else if (a->reg[j] == r) {
              ok = 0;
              break;
            }
          }
        }
      }
      if (!ok) continue;

      /* 3. In entry block 0, never overwrite an incoming argument register
       *    before a later AIR_ARG reads it. */
      if (k == 0) {
        for (unsigned j = def + 1; j < b->end; j++) {
          if (!a->last[j]) continue;
          const AirValue *w = &f->v[j];
          if (w->op == AIR_ARG && l->arg_is_reg[w->imm] &&
              !air_is_xmm_type(w->type) && l->arg_loc[w->imm] == r) {
            ok = 0;
            break;
          }
        }
        if (!ok) continue;
      }

      if (l->holes && !x64_hole_valid(f, a, l, def, def, end, r)) continue;

      a->reg[def] = r;
      a->spill[def] = -1;
      if (a->seg_off) {
        AirSegment *sg = &a->segments[a->seg_off[def]];
        sg->reg = r;
        sg->spill = -1;
      }
    }
  }
}
