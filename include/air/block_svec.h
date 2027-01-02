/* Portable length-agnostic scalable SIMD lowering (`AIR_SVEC`, RVV / std::simd style).
 *
 * Frontends (AIRPL, AIRcc, Aiwnios) emit one target-independent vector loop
 * using AIR_SVEC_VL / AIR_SVEC_SETVL / AIR_SVEC_{LOAD,STORE,SPLAT,LANE,FMADD,
 * CMP_MASK,REDUCE,EXTRACT}. Before backend codegen, air_lower_svec_copy()
 * specializes the function to the active target width:
 *
 *   - x86-64 AVX512F : VL_BYTES = 64 -> native register-SSA AIR_V512 (ZMM + FMA)
 *   - x86-64 + AVX2  : VL_BYTES = 32 -> native register-SSA AIR_V256 (+ FMA3)
 *   - x86-64 SSE2    : VL_BYTES = 16 -> native register-SSA AIR_V128
 *   - AArch64 / Wasm : VL_BYTES = 16 -> native AIR_V128_LANE_MEM (+ Wasm Relaxed
 *                      SIMD f64x2/f32x4.relaxed_madd, relaxed_min/max, bitmask)
 *   - All other targets (RV64, E2K, s390x, x64_no_sse, BC VM, or fallback ops):
 *                      VL = 1        -> exact scalar AIR IR (100% portable!)
 *
 * Future native RVV (vsetvli) and AArch64 SVE (cnt*) backends can consume
 * AIR_SVEC directly without touching any frontend. */
#pragma once

#include "ir.h"
#include "block_ir.h"
#include "x64_reduce.h"
#include <stdlib.h>
#include <string.h>

typedef enum {
  AIR_SVEC_MODE_SCALAR   = 0, /* VL = 1 lane (universal portable fallback) */
  AIR_SVEC_MODE_X64_V128 = 1, /* VL_BYTES = 16, register-SSA x86-64 XMM */
  AIR_SVEC_MODE_X64_V256 = 2, /* VL_BYTES = 32, register-SSA x86-64 YMM */
  AIR_SVEC_MODE_MEM_V128 = 3, /* VL_BYTES = 16, frame-backed AIR_V128_LANE_MEM (Wasm SIMD128) */
  AIR_SVEC_MODE_X64_V512 = 4, /* VL_BYTES = 64, register-SSA x86-64 ZMM (pure AVX-512F) */
  AIR_SVEC_MODE_A64_NEON = 5  /* VL_BYTES = 16, register-SSA AArch64 NEON Q-registers */
} AirSvecMode;

/* Returns 1 iff `f` contains unlowered portable AIR_SVEC_* operations that
 * must be specialized by air_lower_svec_copy() before backend codegen.
 * Concrete lowered AIR_SVEC values/vars (with AIR_V128_* ops and vec_bytes>0)
 * do NOT trigger re-lowering. */
static inline int air_has_svec(const AirFunction *f) {
  if (!f) return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if (op >= AIR_SVEC_VL && op <= AIR_SVEC_EXTRACT)
      return 1;
  }
  return 0;
}

/* Capability-driven width/mode selection for portable AIR_SVEC lowering.
 * Uses AirTargetSimdCaps so ISA feature details stay centralized in simd.h. */
static inline int svec_uses_widen_or_scan(const AirFunction *f) {
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_SVEC_LOAD && v->aux != 0) return 1;
    if (v->op == AIR_SVEC_LANE &&
        (v->aux == AIR_LANE_SCAN_ADD || v->aux == AIR_LANE_SPLAT_LAST))
      return 1;
  }
  return 0;
}

static inline int svec_width_supported(const AirTargetSimdCaps *caps,
                                       const AirFunction *f,
                                       unsigned width_bytes) {
  if (!caps || width_bytes > caps->max_vec_bytes) return 0;
  if (width_bytes == 64u) {
    for (unsigned i = 0; i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (!air_simd_op_is_svec(v->op)) continue;
      if (air_svec_elem_bytes((AirType)v->imm) < caps->v512_min_elem_bytes) return 0;
      if (v->op == AIR_SVEC_LOAD && v->aux != 0) return 0;
      if (v->op == AIR_SVEC_LANE &&
          (v->aux == AIR_LANE_SCAN_ADD || v->aux == AIR_LANE_SPLAT_LAST))
        return 0;
    }
    return 1;
  }
  if (width_bytes == 32u) return 1;
  if (width_bytes == 16u) {
    if (svec_uses_widen_or_scan(f)) return 0;
    if (!caps->reg_ssa) {
      if (f->nv > 4096 || f->nvars > 256) return 0;
      for (unsigned i = 0; i < f->nv; i++) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_SVEC_LANE && (unsigned)v->aux == AIR_LANE_MUL) {
          unsigned eb = air_svec_elem_bytes((AirType)v->imm);
          if (!(caps->mem_mul_widths & eb)) return 0;
        }
      }
    }
    return 1;
  }
  return 0;
}

static inline AirSvecMode air_svec_target_mode(AirTarget target, const AirFunction *f) {
  AirTargetSimdCaps caps = air_target_simd_caps(target, f);
  if (!caps.max_vec_bytes) return AIR_SVEC_MODE_SCALAR;
  if (caps.reg_ssa) {
    if (svec_width_supported(&caps, f, 64u)) return AIR_SVEC_MODE_X64_V512;
    if (svec_width_supported(&caps, f, 32u)) return AIR_SVEC_MODE_X64_V256;
    if (svec_width_supported(&caps, f, 16u))
      return caps.has_neon_mask ? AIR_SVEC_MODE_A64_NEON : AIR_SVEC_MODE_X64_V128;
    return AIR_SVEC_MODE_SCALAR;
  }
  if (caps.mem_v128 && svec_width_supported(&caps, f, 16u))
    return AIR_SVEC_MODE_MEM_V128;
  return AIR_SVEC_MODE_SCALAR;
}

typedef struct {
  AirValue *v;
  unsigned nv, vcap;
} SvecBuf;

static int svec_emit(SvecBuf *b, AirValue val, unsigned *id_out) {
  if (b->nv == b->vcap) {
    unsigned ncap = b->vcap ? b->vcap * 2 : 256;
    if (ncap > AIR_MAX_VALUES) return 0;
    AirValue *nv = (AirValue *)realloc(b->v, ncap * sizeof *nv);
    if (!nv) return 0;
    b->v = nv;
    b->vcap = ncap;
  }
  unsigned id = b->nv++;
  b->v[id] = val;
  if (id_out) *id_out = id;
  return 1;
}

/* Scalar fallback lanes share address formation and two loads. Keep the
 * emitted instruction order the same for multiply and compare-mask. */
static int svec_load_lane_pair(SvecBuf *buf, unsigned fa0, unsigned fa1,
                               unsigned j, unsigned eb, int maux, unsigned ln,
                               unsigned *a0, unsigned *l0, unsigned *l1) {
  unsigned left = fa0, right = fa1;
  if (j) {
    unsigned ov;
    if (!svec_emit(buf, (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=(uint64_t)j * eb,.line=ln}, &ov)) return 0;
    if (!svec_emit(buf, (AirValue){.op=AIR_ADD,.type=AIR_I64,.a=fa0,.b=ov,.line=ln}, &left)) return 0;
    if (!svec_emit(buf, (AirValue){.op=AIR_ADD,.type=AIR_I64,.a=fa1,.b=ov,.line=ln}, &right)) return 0;
  }
  *a0 = left;
  return svec_emit(buf, (AirValue){.op=AIR_LOAD,.type=AIR_I64,.a=left,.aux=maux,.line=ln}, l0) &&
         svec_emit(buf, (AirValue){.op=AIR_LOAD,.type=AIR_I64,.a=right,.aux=maux,.line=ln}, l1);
}

static int svec_mem_aux(AirType et) {
  unsigned eb = air_svec_elem_bytes(et);
  if (air_is_float_type(et)) return (int)(eb | 32u);
  if (air_int_signed(et) && eb < 8) return (int)(eb | 16u);
  return (int)eb;
}

/* Emit a scalar reduction combine step `lhs OP rhs` for lane op `lane` & type `et`. */
static int svec_emit_scalar_combine(SvecBuf *b, AirType et, unsigned lane,
                                    unsigned lhs, unsigned rhs, int line,
                                    unsigned *out_id) {
  AirType rty = air_is_float_type(et) ? et : AIR_I64;
  if (air_is_float_type(et)) {
    if (lane == AIR_LANE_FADD)
      return svec_emit(b, (AirValue){.op=AIR_FADD,.type=et,.a=lhs,.b=rhs,.line=line}, out_id);
    if (lane == AIR_LANE_FMUL)
      return svec_emit(b, (AirValue){.op=AIR_FMUL,.type=et,.a=lhs,.b=rhs,.line=line}, out_id);
    if (lane == AIR_LANE_FMIN || lane == AIR_LANE_FMAX) {
      unsigned cc = (lane == AIR_LANE_FMIN) ? AIR_CC_SLT : AIR_CC_SGT;
      unsigned cmp;
      if (!svec_emit(b, (AirValue){.op=AIR_FCMP,.type=AIR_I64,.a=lhs,.b=rhs,.aux=(int)cc,.line=line}, &cmp))
        return 0;
      return svec_emit(b, (AirValue){.op=AIR_SELECT,.type=et,.a=cmp,.b=lhs,.c=rhs,.line=line}, out_id);
    }
    return 0;
  }
  switch (lane) {
  case AIR_LANE_ADD: return svec_emit(b, (AirValue){.op=AIR_ADD,.type=rty,.a=lhs,.b=rhs,.line=line}, out_id);
  case AIR_LANE_MUL: return svec_emit(b, (AirValue){.op=AIR_MUL,.type=rty,.a=lhs,.b=rhs,.line=line}, out_id);
  case AIR_LANE_AND: return svec_emit(b, (AirValue){.op=AIR_AND,.type=rty,.a=lhs,.b=rhs,.line=line}, out_id);
  case AIR_LANE_OR:  return svec_emit(b, (AirValue){.op=AIR_OR, .type=rty,.a=lhs,.b=rhs,.line=line}, out_id);
  case AIR_LANE_XOR: return svec_emit(b, (AirValue){.op=AIR_XOR,.type=rty,.a=lhs,.b=rhs,.line=line}, out_id);
  case AIR_LANE_MIN_S:
  case AIR_LANE_MAX_S: {
    unsigned cc = (lane == AIR_LANE_MIN_S) ? AIR_CC_SLT : AIR_CC_SGT;
    unsigned cmp;
    if (!svec_emit(b, (AirValue){.op=AIR_ICMP,.type=AIR_I64,.a=lhs,.b=rhs,.aux=(int)cc,.line=line}, &cmp))
      return 0;
    return svec_emit(b, (AirValue){.op=AIR_SELECT,.type=rty,.a=cmp,.b=lhs,.c=rhs,.line=line}, out_id);
  }
  default: return 0;
  }
}

/* Emit a balanced binary-tree horizontal reduction over `lanes` scalars stored
 * contiguously at frame offset `base_off` (or address `base_addr` if `is_frame==0`). */
static int svec_emit_tree_reduce(SvecBuf *b, int is_frame, int64_t base_off,
                                 unsigned base_addr, AirType et,
                                 unsigned lane, unsigned lanes, int line,
                                 unsigned *out_id) {
  unsigned eb = air_svec_elem_bytes(et);
  AirType rty = air_is_float_type(et) ? et : AIR_I64;
  int maux = svec_mem_aux(et);
  unsigned cur[32];
  if (lanes == 0 || lanes > 32) return 0;
  for (unsigned j = 0; j < lanes; j++) {
    unsigned addr;
    if (is_frame) {
      if (!svec_emit(b, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)(base_off + (int64_t)(j * eb)),.line=line}, &addr))
        return 0;
    } else {
      addr = base_addr;
      if (j > 0) {
        unsigned off_v;
        if (!svec_emit(b, (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=(uint64_t)j * eb,.line=line}, &off_v))
          return 0;
        if (!svec_emit(b, (AirValue){.op=AIR_ADD,.type=AIR_I64,.a=base_addr,.b=off_v,.line=line}, &addr))
          return 0;
      }
    }
    if (!svec_emit(b, (AirValue){.op=AIR_LOAD,.type=rty,.a=addr,.aux=maux,.line=line}, &cur[j]))
      return 0;
  }
  unsigned n = lanes;
  while (n > 1) {
    unsigned half = n / 2;
    for (unsigned j = 0; j < half; j++) {
      if (!svec_emit_scalar_combine(b, et, lane, cur[2 * j], cur[2 * j + 1], line, &cur[j]))
        return 0;
    }
    n = half;
  }
  *out_id = cur[0];
  return 1;
}

static void air_free_svec_copy(AirFunction *f) {
  if (!f) return;
  free(f->v);
  free(f->block);
  free(f->vars);
  free(f->call_args);
  free(f->edge_arg_off);
  free(f->edge_args);
  memset(f, 0, sizeof *f);
}

/* Lower every AIR_SVEC type/operation in `f` into a target-legalized copy `out`.
 * On failure, cleans up `out` and returns 0. */
static int air_lower_svec_copy_mode(AirTarget target, const AirFunction *f, AirFunction *out,
                                    int typed) {
  memset(out, 0, sizeof *out);
  if (!f || !f->v || !f->block || !f->nb) return 0;

  AirTargetSimdCaps caps = air_target_simd_caps(target, f);
  AirSvecMode mode = air_svec_target_mode(target, f);
  unsigned vbytes = (mode == AIR_SVEC_MODE_X64_V512) ? 64u
                  : (mode == AIR_SVEC_MODE_X64_V256) ? 32u
                  : (mode == AIR_SVEC_MODE_X64_V128 || mode == AIR_SVEC_MODE_MEM_V128 ||
                     mode == AIR_SVEC_MODE_A64_NEON) ? 16u
                  : 0u;

  *out = *f;
  out->block_lines = NULL;
  out->block_line_cap = 0;
  out->edge_arg_off = NULL;
  out->edge_args = NULL;
  out->edge_cap = 0;
  out->edge_arg_cap = 0;
  out->v = NULL;
  out->block = NULL;
  out->vars = NULL;
  out->call_args = NULL;

  /* Infer scalar element type of each AIR_SVEC SSA value and AirVar so scalar
   * fallback (and typed loads/stores) know the exact lane AirType. */
  AirType *val_et = (AirType *)calloc(f->nv ? f->nv : 1, sizeof *val_et);
  AirType *var_et = (AirType *)calloc(f->nvars ? f->nvars : 1, sizeof *var_et);
  unsigned *map = (unsigned *)calloc(f->nv ? f->nv : 1, sizeof *map);
  int64_t *mem_var_off = NULL, *mem_val_off = NULL;
  if (!val_et || !var_et || !map) goto fail;

  for (unsigned i = 0; i < f->nv; i++) val_et[i] = AIR_I64;
  for (unsigned v = 0; v < f->nvars; v++) var_et[v] = AIR_I64;
  for (int pass = 0; pass < 3; pass++) {
    for (unsigned i = 0; i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_SVEC_LOAD || v->op == AIR_SVEC_SPLAT ||
          v->op == AIR_SVEC_LANE || v->op == AIR_SVEC_FMADD) {
        val_et[i] = (AirType)v->imm;
      } else if (v->op == AIR_COPY && v->type == AIR_SVEC && v->a < f->nv) {
        val_et[i] = val_et[v->a];
      } else if (v->op == AIR_VSET && v->imm < f->nvars &&
                 f->vars[v->imm].type == AIR_SVEC && v->a < f->nv) {
        var_et[v->imm] = val_et[v->a];
      } else if (v->op == AIR_VGET && v->type == AIR_SVEC && v->imm < f->nvars) {
        val_et[i] = var_et[v->imm];
      }
    }
  }

  /* Copy and rewrite AirVar types. */
  if (f->nvars) {
    out->vars = (AirVar *)malloc(f->nvars * sizeof *out->vars);
    if (!out->vars) goto fail;
    memcpy(out->vars, f->vars, f->nvars * sizeof *out->vars);
    out->varcap = f->nvars;
    for (unsigned v = 0; v < f->nvars; v++) {
      if (out->vars[v].type != AIR_SVEC) continue;
      if (vbytes > 0 && mode != AIR_SVEC_MODE_MEM_V128) {
        out->vars[v].type = AIR_SVEC;
        out->vars[v].vec_bytes = (uint8_t)vbytes;
      } else if (mode == AIR_SVEC_MODE_MEM_V128) {
        out->vars[v].type = AIR_U64;
        out->vars[v].vec_bytes = 0;
      } else {
        out->vars[v].type = air_is_float_type(var_et[v]) ? var_et[v] : AIR_I64;
        out->vars[v].vec_bytes = 0;
      }
    }
  }

  out->block = (AirBlock *)malloc(f->nb * sizeof *out->block);
  if (!out->block) goto fail;
  out->bcap = f->nb;

  /* Allocate private frame scratch when REDUCE, EXTRACT, SSE2/wide CMP_MASK,
   * or MEM_V128 vector homes require aligned stack backing. */
  int need_scratch = 0;
  int is_rr_mode = (mode == AIR_SVEC_MODE_X64_V512 || mode == AIR_SVEC_MODE_X64_V256 ||
                    mode == AIR_SVEC_MODE_X64_V128 || mode == AIR_SVEC_MODE_A64_NEON);
  int keep_folds = typed && target == AIR_TARGET_X64_SYSV && f->is_aot;
  if (is_rr_mode) {
    for (unsigned i = 0; i < f->nv; i++) {
      AirOp op = f->v[i].op;
      /* The shared scratch allocation must hold the maximum requirement
       * across the function, regardless of the ordering of operations. */
      if (!need_scratch && (op == AIR_SVEC_EXTRACT || op == AIR_SVEC_REDUCE))
        need_scratch = !(op == AIR_SVEC_REDUCE && keep_folds &&
                         x64_can_reduce_width(f, &f->v[i], vbytes));
      if (op == AIR_SVEC_CMP_MASK) {
        AirType et = (AirType)f->v[i].imm;
        unsigned eb = air_svec_elem_bytes(et);
        if (!air_is_float_type(et) &&
            (eb == 2 || (mode == AIR_SVEC_MODE_A64_NEON && eb == 1) ||
             (mode == AIR_SVEC_MODE_X64_V128 && eb == 8)))
          need_scratch = 2; /* two vectors for lane-by-lane compare */
      }
      if (!need_scratch && op == AIR_SVEC_SPLAT && mode == AIR_SVEC_MODE_X64_V128 &&
          air_svec_elem_bytes((AirType)f->v[i].imm) < 4)
        need_scratch = 1;
      if (op == AIR_SVEC_LANE && f->v[i].aux == AIR_LANE_MUL &&
          (mode == AIR_SVEC_MODE_X64_V128 || air_svec_elem_bytes((AirType)f->v[i].imm) == 8))
        need_scratch = 2;
    }
  }
  int64_t scratch0_off = 0, scratch1_off = 0;
  if (need_scratch > 0) {
    int align = (vbytes > 32u) ? 63 : 31;
    int fs = ((out->frame_size + align) & ~align) + (int)vbytes;
    scratch0_off = -(int64_t)fs;
    if (need_scratch > 1) {
      fs += (int)vbytes;
      scratch1_off = -(int64_t)fs;
    }
    out->frame_size = fs;
  }

  /* Frame-backed 16-byte vector homes for AArch64 NEON / Wasm SIMD128. */
  if (mode == AIR_SVEC_MODE_MEM_V128) {
    mem_var_off = (int64_t *)calloc(f->nvars ? f->nvars : 1, sizeof *mem_var_off);
    mem_val_off = (int64_t *)calloc(f->nv ? f->nv : 1, sizeof *mem_val_off);
    if (!mem_var_off || !mem_val_off) goto fail;
    int fs = (out->frame_size + 15) & ~15;
    for (unsigned v = 0; v < f->nvars; v++) {
      if (f->vars[v].type == AIR_SVEC) {
        fs += 16;
        mem_var_off[v] = -(int64_t)fs;
      }
    }
    /* Reserve a shared 16B scalar-splat cell + per-block SSA slots. */
    fs += 16;
    scratch0_off = -(int64_t)fs;
    int max_blk_fs = fs;
    for (unsigned k = 0; k < f->nb; k++) {
      int bfs = fs;
      for (unsigned i = f->block[k].start; i < f->block[k].end; i++) {
        if (f->v[i].type == AIR_SVEC) {
          bfs += 16;
          mem_val_off[i] = -(int64_t)bfs;
        }
      }
      if (bfs > max_blk_fs) max_blk_fs = bfs;
    }
    out->frame_size = max_blk_fs;
  }

  SvecBuf buf = {0};
  buf.vcap = f->nv ? f->nv * 2 : 64;
  buf.v = (AirValue *)malloc(buf.vcap * sizeof *buf.v);
  if (!buf.v) goto fail;

  AirType vec_ty = (vbytes > 0 && mode != AIR_SVEC_MODE_MEM_V128) ? AIR_SVEC : AIR_U64;
  uint8_t vec_vb = (vec_ty == AIR_SVEC) ? (uint8_t)vbytes : 0u;

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *sb = &f->block[k];
    AirBlock *db = &out->block[k];
    *db = *sb;
    if (f->ssa_mode) {
      db->param_start = buf.nv;
      uint32_t ps = air_block_param_start(sb);
      for (uint32_t i = ps; i < sb->start; i++) {
        AirValue pv = f->v[i];
        if (pv.type == AIR_SVEC) {
          pv.type = (mode == AIR_SVEC_MODE_SCALAR)
                    ? (air_is_float_type(val_et[i]) ? val_et[i] : AIR_I64)
                    : vec_ty;
          pv.vec_bytes = (pv.type == AIR_SVEC) ? vec_vb : 0u;
        }
        if (!svec_emit(&buf, pv, &map[i])) goto fail_buf;
      }
    }
    db->start = buf.nv;

    for (unsigned i = sb->start; i < sb->end; i++) {
      const AirValue *v = &f->v[i];
      int ln = v->line;
      int ar = air_mode_arity(v->op, v->aux);
      unsigned ma = (ar >= 1 && v->a < f->nv) ? map[v->a] : v->a;
      unsigned mb = (ar >= 2 && v->b < f->nv) ? map[v->b] : v->b;
      unsigned mc = (ar >= 3 && v->c < f->nv) ? map[v->c] : v->c;

      /* ---- Non-SVEC instructions: copy with remapped operands ---- */
      if (v->op < AIR_SVEC_VL || v->op > AIR_SVEC_EXTRACT) {
        if (mode == AIR_SVEC_MODE_MEM_V128 &&
            (v->type == AIR_SVEC || (v->op == AIR_VSET && v->imm < f->nvars &&
                                     f->vars[v->imm].type == AIR_SVEC))) {
          /* MEM_V128: VGET / VSET / COPY move 16B via V128_BIN_MEM(OR) so both
           * AArch64 NEON and Wasm SIMD128 leaf-frame checks accept it cleanly. */
          int64_t dst_off = (v->op == AIR_VSET) ? mem_var_off[v->imm] : mem_val_off[i];
          int64_t src_off = (v->op == AIR_VGET) ? mem_var_off[v->imm] : mem_val_off[v->a];
          unsigned da, sa, cp;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)dst_off,.line=ln}, &da)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)src_off,.line=ln}, &sa)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=da,.b=sa,.c=sa,.aux=AIR_VEC_OR,.line=ln}, &cp)) goto fail_buf;
          map[i] = da;
          continue;
        }
        AirValue nv = *v;
        if (ar >= 1) nv.a = ma;
        if (ar >= 2) nv.b = mb;
        if (ar >= 3) nv.c = mc;
        if (nv.type == AIR_SVEC) {
          nv.type = (mode == AIR_SVEC_MODE_SCALAR)
                    ? (air_is_float_type(val_et[i]) ? val_et[i] : AIR_I64)
                    : vec_ty;
          nv.vec_bytes = (nv.type == AIR_SVEC) ? vec_vb : 0u;
        }
        if (nv.op == AIR_VSET && nv.imm < f->nvars && f->vars[nv.imm].type == AIR_SVEC)
          nv.type = out->vars[nv.imm].type;
        if (!svec_emit(&buf, nv, &map[i])) goto fail_buf;
        continue;
      }

      /* ---- Scalable vector ops: dispatch by target mode ---- */
      AirType et = (AirType)v->imm;
      unsigned eb = air_svec_elem_bytes(et);
      unsigned vl = vbytes ? (vbytes / eb) : 1u;
      int is_fp = air_is_float_type(et);

      if (v->op == AIR_SVEC_VL) {
        if (!svec_emit(&buf, (AirValue){.op=AIR_IMM,.type=v->type,.imm=vl,.line=ln}, &map[i]))
          goto fail_buf;
        continue;
      }

      if (v->op == AIR_SVEC_SETVL) {
        /* RVV vsetvli equivalent: min(rem, VL_MAX). */
        unsigned vlim, cond;
        if (!svec_emit(&buf, (AirValue){.op=AIR_IMM,.type=v->type,.imm=vl,.line=ln}, &vlim)) goto fail_buf;
        if (!svec_emit(&buf, (AirValue){.op=AIR_ICMP,.type=AIR_I64,.a=ma,.b=vlim,.aux=AIR_CC_ULT,.line=ln}, &cond)) goto fail_buf;
        if (!svec_emit(&buf, (AirValue){.op=AIR_SELECT,.type=v->type,.a=cond,.b=ma,.c=vlim,.line=ln}, &map[i])) goto fail_buf;
        continue;
      }

      /* ---- Mode 1, 2, 4 & 5: Native Register-SSA x86-64 (XMM/YMM/ZMM) & AArch64 NEON (Q) ---- */
      if (is_rr_mode) {
        int is512 = (mode == AIR_SVEC_MODE_X64_V512);
        int is256 = (mode == AIR_SVEC_MODE_X64_V256);
        int is_a64 = (mode == AIR_SVEC_MODE_A64_NEON);
        int is_wide = is512 || is256;
        AirOp op_ld  = AIR_V128_LOAD;
        AirOp op_st  = AIR_V128_STORE;
        AirOp op_spl = AIR_V128_SPLAT_RR;
        AirOp op_ln  = AIR_V128_LANE_RR;
        AirOp op_cm  = AIR_VEC_CMP_MASK;

        if (v->op == AIR_SVEC_LOAD) {
          /* Never silently drop active-lane span predication to a full-width load. */
          if (air_form_kind(v->form) == AIR_FORM_SPAN) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=op_ld,.type=vec_ty,.vec_bytes=vec_vb,.a=ma,.aux=v->aux,.line=ln}, &map[i])) goto fail_buf;
        } else if (v->op == AIR_SVEC_STORE) {
          /* Never silently drop active-lane span predication to a full-width store. */
          if (air_form_kind(v->form) == AIR_FORM_SPAN) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=ma,.b=mb,.line=ln}, &map[i])) goto fail_buf;
        } else if (v->op == AIR_SVEC_SPLAT) {
          if (mode == AIR_SVEC_MODE_X64_V128 && eb < 4) {
            /* SSE2 lacks vpbroadcast{b,w}: fill scratch and load 16B SVEC. */
            unsigned fa, sp;
            if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch0_off,.line=ln}, &fa)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_STORE,.type=AIR_I64,.a=fa,.b=ma,.aux=(int)eb,.line=ln}, &sp)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_MEM,.type=AIR_U64,.a=fa,.b=fa,.c=fa,.aux=AIR_LANE_SPLAT,.imm=eb,.line=ln}, &sp)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LOAD,.type=AIR_SVEC,.vec_bytes=16,.a=fa,.line=ln}, &map[i])) goto fail_buf;
          } else {
            if (!svec_emit(&buf, (AirValue){.op=op_spl,.type=vec_ty,.vec_bytes=vec_vb,.a=ma,.imm=eb,.line=ln}, &map[i])) goto fail_buf;
          }
        } else if (v->op == AIR_SVEC_LANE) {
          if (v->aux == AIR_LANE_MUL && (mode == AIR_SVEC_MODE_X64_V128 || eb == 8)) {
            /* Lane-wise fallback for I64 mul / SSE2 int mul through frame scratch. */
            unsigned fa0, fa1, s0, s1;
            if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch0_off,.line=ln}, &fa0)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch1_off,.line=ln}, &fa1)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=fa0,.b=ma,.line=ln}, &s0)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=fa1,.b=mb,.line=ln}, &s1)) goto fail_buf;
            int maux = svec_mem_aux(et);
            for (unsigned j = 0; j < vl; j++) {
              unsigned a0, l0, l1, pr, st;
              if (!svec_load_lane_pair(&buf, fa0, fa1, j, eb, maux, ln, &a0, &l0, &l1)) goto fail_buf;
              if (!svec_emit(&buf, (AirValue){.op=AIR_MUL,.type=AIR_I64,.a=l0,.b=l1,.line=ln}, &pr)) goto fail_buf;
              if (!svec_emit(&buf, (AirValue){.op=AIR_STORE,.type=AIR_I64,.a=a0,.b=pr,.aux=(int)eb,.line=ln}, &st)) goto fail_buf;
            }
            if (!svec_emit(&buf, (AirValue){.op=op_ld,.type=vec_ty,.vec_bytes=vec_vb,.a=fa0,.line=ln}, &map[i])) goto fail_buf;
          } else {
            if (!svec_emit(&buf, (AirValue){.op=op_ln,.type=vec_ty,.vec_bytes=vec_vb,.a=ma,.b=mb,.aux=v->aux,.imm=eb,.line=ln}, &map[i]))
              goto fail_buf;
          }
        } else if (v->op == AIR_SVEC_FMADD) {
          if (is_wide || is_a64) {
            if (!svec_emit(&buf, (AirValue){.op=AIR_V256_FMADD_RR,.type=vec_ty,.vec_bytes=vec_vb,.a=ma,.b=mb,.c=mc,.imm=eb,.line=ln}, &map[i]))
              goto fail_buf;
          } else {
            unsigned prod;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_RR,.type=AIR_SVEC,.vec_bytes=16,.a=ma,.b=mb,.aux=AIR_LANE_FMUL,.imm=eb,.line=ln}, &prod))
              goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_RR,.type=AIR_SVEC,.vec_bytes=16,.a=prod,.b=mc,.aux=AIR_LANE_FADD,.imm=eb,.line=ln}, &map[i]))
              goto fail_buf;
          }
        } else if (v->op == AIR_SVEC_CMP_MASK) {
          if (!is_fp && (eb == 2 || (is_a64 && eb == 1) ||
                         (mode == AIR_SVEC_MODE_X64_V128 && eb == 8))) {
            /* Spill-and-pack exact 1-bit-per-lane mask for SSE2 64-bit INT / 16-bit INT. */
            unsigned fa0, fa1, s0, s1, acc;
            if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch0_off,.line=ln}, &fa0)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch1_off,.line=ln}, &fa1)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=fa0,.b=ma,.line=ln}, &s0)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=fa1,.b=mb,.line=ln}, &s1)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_IMM,.type=v->type,.imm=0,.line=ln}, &acc)) goto fail_buf;
            int maux = svec_mem_aux(et);
            for (unsigned j = 0; j < vl; j++) {
              unsigned a0, l0, l1, c, bit;
              if (!svec_load_lane_pair(&buf, fa0, fa1, j, eb, maux, ln, &a0, &l0, &l1)) goto fail_buf;
              if (!svec_emit(&buf, (AirValue){.op=AIR_ICMP,.type=AIR_I64,.a=l0,.b=l1,.aux=v->aux,.line=ln}, &c)) goto fail_buf;
              bit = c;
              if (j) {
                unsigned sh;
                if (!svec_emit(&buf, (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=j,.line=ln}, &sh)) goto fail_buf;
                if (!svec_emit(&buf, (AirValue){.op=AIR_SHL,.type=AIR_I64,.a=c,.b=sh,.line=ln}, &bit)) goto fail_buf;
              }
              if (!svec_emit(&buf, (AirValue){.op=AIR_OR,.type=v->type,.a=acc,.b=bit,.line=ln}, &acc)) goto fail_buf;
            }
            map[i] = acc;
          } else {
            int caux = v->aux | (is_fp ? AIR_CMP_MASK_FP : 0);
            if (!svec_emit(&buf, (AirValue){.op=op_cm,.type=v->type,.a=ma,.b=mb,.aux=caux,.imm=eb,.line=ln}, &map[i]))
              goto fail_buf;
          }
        } else if (v->op == AIR_SVEC_REDUCE) {
          if (keep_folds && x64_can_reduce_width(f, v, vbytes)) {
            AirValue nv = *v;
            nv.a = ma;
            if (!svec_emit(&buf, nv, &map[i])) goto fail_buf;
            continue;
          }
          unsigned fa, st;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch0_off,.line=ln}, &fa)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=fa,.b=ma,.line=ln}, &st)) goto fail_buf;
          if (!svec_emit_tree_reduce(&buf, 1, scratch0_off, 0, et, (unsigned)v->aux, vl, ln, &map[i])) goto fail_buf;
        } else if (v->op == AIR_SVEC_EXTRACT) {
          unsigned fa, st, off_v, addr;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch0_off,.line=ln}, &fa)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=op_st,.type=vec_ty,.vec_bytes=vec_vb,.a=fa,.b=ma,.line=ln}, &st)) goto fail_buf;
          if (eb == 1) {
            off_v = mb;
          } else {
            unsigned sh;
            if (!svec_emit(&buf, (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=(unsigned)__builtin_ctz(eb),.line=ln}, &sh)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_SHL,.type=AIR_I64,.a=mb,.b=sh,.line=ln}, &off_v)) goto fail_buf;
          }
          if (!svec_emit(&buf, (AirValue){.op=AIR_ADD,.type=AIR_I64,.a=fa,.b=off_v,.line=ln}, &addr)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_LOAD,.type=v->type,.a=addr,.aux=svec_mem_aux(et),.line=ln}, &map[i])) goto fail_buf;
        }
        continue;
      }

      /* ---- Mode 3: Frame-backed 128-bit SIMD (AArch64 NEON / Wasm SIMD128) ---- */
      if (mode == AIR_SVEC_MODE_MEM_V128) {
        if (v->op == AIR_SVEC_LOAD) {
          unsigned da, cp;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)mem_val_off[i],.line=ln}, &da)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=da,.b=ma,.c=ma,.aux=AIR_VEC_OR,.line=ln}, &cp)) goto fail_buf;
          map[i] = da;
        } else if (v->op == AIR_SVEC_STORE) {
          unsigned cp;
          if (!svec_emit(&buf, (AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=ma,.b=mb,.c=mb,.aux=AIR_VEC_OR,.line=ln}, &cp)) goto fail_buf;
          map[i] = cp;
        } else if (v->op == AIR_SVEC_SPLAT) {
          unsigned sa, st, da, sp;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)scratch0_off,.line=ln}, &sa)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_STORE,.type=is_fp?et:AIR_I64,.a=sa,.b=ma,.aux=svec_mem_aux(et)&~16,.line=ln}, &st)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)mem_val_off[i],.line=ln}, &da)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_MEM,.type=AIR_U64,.a=da,.b=sa,.c=sa,.aux=AIR_LANE_SPLAT,.imm=eb,.line=ln}, &sp)) goto fail_buf;
          map[i] = da;
        } else if (v->op == AIR_SVEC_LANE) {
          unsigned da, op;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)mem_val_off[i],.line=ln}, &da)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_MEM,.type=AIR_U64,.a=da,.b=ma,.c=mb,.aux=v->aux,.imm=eb,.line=ln}, &op)) goto fail_buf;
          map[i] = da;
        } else if (v->op == AIR_SVEC_FMADD) {
          unsigned da;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FRAME_ADDR,.type=AIR_I64,.imm=(uint64_t)mem_val_off[i],.line=ln}, &da)) goto fail_buf;
          if (caps.relaxed_fma && (eb == 4 || eb == 8)) {
            /* Single-instruction Wasm Relaxed SIMD f32x4/f64x2.relaxed_madd! */
            unsigned cp, fma;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=da,.b=mc,.c=mc,.aux=AIR_VEC_OR,.line=ln}, &cp)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_FMA_ACCUM_MEM,.type=AIR_U64,.a=da,.b=ma,.c=mb,.aux=(int)eb,.imm=0,.line=ln}, &fma)) goto fail_buf;
          } else {
            unsigned mul, add;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_MEM,.type=AIR_U64,.a=da,.b=ma,.c=mb,.aux=AIR_LANE_FMUL,.imm=eb,.line=ln}, &mul)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_V128_LANE_MEM,.type=AIR_U64,.a=da,.b=da,.c=mc,.aux=AIR_LANE_FADD,.imm=eb,.line=ln}, &add)) goto fail_buf;
          }
          map[i] = da;
        } else if (v->op == AIR_SVEC_CMP_MASK) {
          int caux = v->aux | (is_fp ? AIR_CMP_MASK_FP : 0);
          if (!svec_emit(&buf, (AirValue){.op=AIR_VEC_CMP_MASK,.type=v->type,.a=ma,.b=mb,.aux=caux,.imm=eb,.line=ln}, &map[i]))
            goto fail_buf;
        } else if (v->op == AIR_SVEC_REDUCE) {
          if (!svec_emit_tree_reduce(&buf, 1, mem_val_off[v->a], 0, et, (unsigned)v->aux, vl, ln, &map[i])) goto fail_buf;
        } else if (v->op == AIR_SVEC_EXTRACT) {
          unsigned off_v, addr;
          if (eb == 1) off_v = mb;
          else {
            unsigned sh;
            if (!svec_emit(&buf, (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=(unsigned)__builtin_ctz(eb),.line=ln}, &sh)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_SHL,.type=AIR_I64,.a=mb,.b=sh,.line=ln}, &off_v)) goto fail_buf;
          }
          if (!svec_emit(&buf, (AirValue){.op=AIR_ADD,.type=AIR_I64,.a=ma,.b=off_v,.line=ln}, &addr)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_LOAD,.type=v->type,.a=addr,.aux=svec_mem_aux(et),.line=ln}, &map[i])) goto fail_buf;
        }
        continue;
      }

      /* ---- Mode 0: Universal Scalar Fallback (VL = 1 lane, every target) ---- */
      AirType sty = is_fp ? et : AIR_I64;
      if (v->op == AIR_SVEC_LOAD) {
        static const AirType wsrc[7] = {AIR_I64, AIR_I8, AIR_I16, AIR_I32, AIR_U8, AIR_U16, AIR_U32};
        AirType ld_et = (v->aux >= 1 && v->aux <= 6) ? wsrc[v->aux] : et;
        if (!svec_emit(&buf, (AirValue){.op=AIR_LOAD,.type=sty,.a=ma,.aux=svec_mem_aux(ld_et),.line=ln}, &map[i]))
          goto fail_buf;
      } else if (v->op == AIR_SVEC_STORE) {
        if (!svec_emit(&buf, (AirValue){.op=AIR_STORE,.type=sty,.a=ma,.b=mb,.aux=svec_mem_aux(et)&~16,.line=ln}, &map[i]))
          goto fail_buf;
      } else if (v->op == AIR_SVEC_SPLAT || v->op == AIR_SVEC_REDUCE || v->op == AIR_SVEC_EXTRACT) {
        AirType dst_ty = (v->op == AIR_SVEC_SPLAT) ? sty : v->type;
        if (!svec_emit(&buf, (AirValue){.op=AIR_COPY,.type=dst_ty,.a=ma,.line=ln}, &map[i]))
          goto fail_buf;
      } else if (v->op == AIR_SVEC_LANE) {
        unsigned lane = (unsigned)v->aux;
        if (lane == AIR_LANE_SCAN_ADD || lane == AIR_LANE_SPLAT_LAST) {
          if (!svec_emit(&buf, (AirValue){.op=AIR_COPY,.type=sty,.a=ma,.line=ln}, &map[i])) goto fail_buf;
        } else if (lane == AIR_LANE_FSQRT) {
          if (!svec_emit(&buf, (AirValue){.op=AIR_FSQRT,.type=et,.a=ma,.line=ln}, &map[i])) goto fail_buf;
        } else if (lane == AIR_LANE_FADD || lane == AIR_LANE_FSUB ||
                   lane == AIR_LANE_FMUL || lane == AIR_LANE_FDIV) {
          AirOp fop = air_lane_op_to_scalar(lane);
          if (!svec_emit(&buf, (AirValue){.op=fop,.type=et,.a=ma,.b=mb,.line=ln}, &map[i])) goto fail_buf;
        } else if (lane == AIR_LANE_FMIN || lane == AIR_LANE_FMAX) {
          if (!svec_emit_scalar_combine(&buf, et, lane, ma, mb, ln, &map[i])) goto fail_buf;
        } else if (is_fp && (lane == AIR_LANE_AND || lane == AIR_LANE_OR ||
                             lane == AIR_LANE_XOR || lane == AIR_LANE_ANDN)) {
          /* Bitwise sign/abs mask on scalar FP lane via bitcast (operands may
           * already be integer bitmasks from SVEC_SPLAT(I64, ...)). */
          unsigned ia = ma, ib = mb, ir;
          if (air_is_float_type(buf.v[ma].type)) {
            if (!svec_emit(&buf, (AirValue){.op=AIR_BITCAST_F2I,.type=AIR_I64,.a=ma,.line=ln}, &ia)) goto fail_buf;
          }
          if (air_is_float_type(buf.v[mb].type)) {
            if (!svec_emit(&buf, (AirValue){.op=AIR_BITCAST_F2I,.type=AIR_I64,.a=mb,.line=ln}, &ib)) goto fail_buf;
          }
          if (lane == AIR_LANE_ANDN) {
            unsigned na;
            if (!svec_emit(&buf, (AirValue){.op=AIR_BNOT,.type=AIR_I64,.a=ia,.line=ln}, &na)) goto fail_buf;
            if (!svec_emit(&buf, (AirValue){.op=AIR_AND,.type=AIR_I64,.a=na,.b=ib,.line=ln}, &ir)) goto fail_buf;
          } else {
            AirOp bop = air_lane_op_to_scalar(lane);
            if (!svec_emit(&buf, (AirValue){.op=bop,.type=AIR_I64,.a=ia,.b=ib,.line=ln}, &ir)) goto fail_buf;
          }
          if (!svec_emit(&buf, (AirValue){.op=AIR_BITCAST_I2F,.type=et,.a=ir,.line=ln}, &map[i])) goto fail_buf;
        } else if (lane == AIR_LANE_ANDN) {
          unsigned na;
          if (!svec_emit(&buf, (AirValue){.op=AIR_BNOT,.type=AIR_I64,.a=ma,.line=ln}, &na)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_AND,.type=AIR_I64,.a=na,.b=mb,.line=ln}, &map[i])) goto fail_buf;
        } else {
          AirOp iop = air_lane_op_to_scalar(lane);
          if (iop == AIR_NOP) iop = AIR_XOR;
          if (!svec_emit(&buf, (AirValue){.op=iop,.type=AIR_I64,.a=ma,.b=mb,.line=ln}, &map[i])) goto fail_buf;
        }
      } else if (v->op == AIR_SVEC_FMADD) {
        if (caps.scalar_fma) {
          if (!svec_emit(&buf, (AirValue){.op=AIR_FMA,.type=et,.a=ma,.b=mb,.c=mc,.line=ln}, &map[i])) goto fail_buf;
        } else {
          unsigned pr;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FMUL,.type=et,.a=ma,.b=mb,.line=ln}, &pr)) goto fail_buf;
          if (!svec_emit(&buf, (AirValue){.op=AIR_FADD,.type=et,.a=pr,.b=mc,.line=ln}, &map[i])) goto fail_buf;
        }
      } else if (v->op == AIR_SVEC_CMP_MASK) {
        AirOp cop = is_fp ? AIR_FCMP : AIR_ICMP;
        if (!svec_emit(&buf, (AirValue){.op=cop,.type=v->type,.a=ma,.b=mb,.aux=v->aux,.line=ln}, &map[i]))
          goto fail_buf;
      }
    }

    db->end = buf.nv;
    if (air_exit_has_value(sb->exit) && sb->result < f->nv)
      db->result = map[sb->result];
  }

  /* Remap call arguments if the function contains any calls. */
  if (f->ncall_args && f->call_args) {
    out->call_args = (AirCallArg *)malloc(f->ncall_args * sizeof *out->call_args);
    if (!out->call_args) goto fail_buf;
    memcpy(out->call_args, f->call_args, f->ncall_args * sizeof *out->call_args);
    out->call_argcap = f->ncall_args;
    for (unsigned j = 0; j < f->ncall_args; j++) {
      if (out->call_args[j].val < f->nv)
        out->call_args[j].val = map[out->call_args[j].val];
    }
  }

  /* Clone and remap SSA edge tuples when f->ssa_mode != 0. */
  if (f->ssa_mode && f->nedges && f->edge_arg_off) {
    out->edge_arg_off = (uint32_t *)malloc((f->nedges + 1u) * sizeof(uint32_t));
    if (!out->edge_arg_off) goto fail_buf;
    memcpy(out->edge_arg_off, f->edge_arg_off, (f->nedges + 1u) * sizeof(uint32_t));
    out->nedges = f->nedges;
    out->edge_cap = f->nedges;
    if (f->nedge_args && f->edge_args) {
      out->edge_args = (uint32_t *)malloc(f->nedge_args * sizeof(uint32_t));
      if (!out->edge_args) goto fail_buf;
      for (uint32_t j = 0; j < f->nedge_args; j++) {
        uint32_t u = f->edge_args[j];
        out->edge_args[j] = (u == UINT32_MAX || u >= f->nv) ? u : map[u];
      }
      out->nedge_args = f->nedge_args;
      out->edge_arg_cap = f->nedge_args;
    }
  }

  out->v = buf.v;
  out->nv = buf.nv;
  out->vcap = buf.vcap;
  free(val_et);
  free(var_et);
  free(map);
  free(mem_var_off);
  free(mem_val_off);
  return 1;

fail_buf:
  free(buf.v);
fail:
  free(val_et);
  free(var_et);
  free(map);
  free(mem_var_off);
  free(mem_val_off);
  air_free_svec_copy(out);
  return 0;
}

static inline int air_lower_svec_copy(AirTarget target, const AirFunction *f, AirFunction *out) {
  return air_lower_svec_copy_mode(target, f, out, 0);
}
