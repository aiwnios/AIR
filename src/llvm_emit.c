#include "air/llvm_emit.h"
#include "air/atomic_rmw.h"
#include "air/text.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char *data;
  size_t len, cap;
  int oom;
} AirLlvmBuf;

static void lb_printf(AirLlvmBuf *b, const char *fmt, ...) {
  if (b->oom) return;
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need < 0) {
    va_end(ap2);
    b->oom = 1;
    return;
  }
  if (b->len + (size_t)need + 1 > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 4096;
    while (nc < b->len + (size_t)need + 1) nc *= 2;
    char *p = (char *)realloc(b->data, nc);
    if (!p) {
      va_end(ap2);
      b->oom = 1;
      return;
    }
    b->data = p;
    b->cap = nc;
  }
  vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
  b->len += (size_t)need;
  va_end(ap2);
}

static int llvm_is_f64_type(AirType t) { return t == AIR_F64; }
static int llvm_is_f32_type(AirType t) { return t == AIR_F32; }
static int llvm_is_float_type(AirType t) { return t == AIR_F64 || t == AIR_F32; }

static const char *llvm_val_type(AirType t) {
  if (t == AIR_F64) return "double";
  if (t == AIR_F32) return "float";
  return "i64";
}

static int llvm_valid_ident(const char *s) {
  if (!s || !*s) return 0;
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '_' || *p == '.' || *p == '$'))
      return 0;
  }
  return 1;
}

/* Keep a proved in-frame byte address as a pointer for this memory operation.
 * Treat all other uses of the AIR integer address normally. In particular,
 * this proves nothing about pointer arguments, escaped values or alignment.
 * All arithmetic below is unsigned, like the underlying i64 add/sub. */
static int llvm_const_frame_access(const AirFunction *f, unsigned addr,
                                   uint64_t frame_neg, uint64_t frame_total,
                                   unsigned width, uint64_t *offset) {
  const AirValue *v = &f->v[addr];
  if ((v->op != AIR_ADD && v->op != AIR_SUB) || air_int_width(v->type) != 64)
    return 0;
  const AirValue *base = &f->v[v->a], *delta = &f->v[v->b];
  if (v->op == AIR_ADD && base->op == AIR_IMM) {
    const AirValue *t = base; base = delta; delta = t;
  }
  if (base->op != AIR_FRAME_ADDR || base->aux || air_int_width(base->type) != 64 ||
      delta->op != AIR_IMM || air_int_width(delta->type) != 64 ||
      delta->symbol_kind != AIR_SYMBOL_NONE)
    return 0;
  uint64_t start = frame_neg + base->imm;
  uint64_t end = v->op == AIR_ADD ? start + delta->imm : start - delta->imm;
  if (start >= frame_total || width > frame_total || end > frame_total - width)
    return 0;
  *offset = end;
  return 1;
}

static const char *llvm_icmp_pred(int cc) {
  switch ((AirCc)cc) {
  case AIR_CC_EQ:  return "eq";
  case AIR_CC_NE:  return "ne";
  case AIR_CC_SLT: return "slt";
  case AIR_CC_SLE: return "sle";
  case AIR_CC_SGT: return "sgt";
  case AIR_CC_SGE: return "sge";
  case AIR_CC_ULT: return "ult";
  case AIR_CC_ULE: return "ule";
  case AIR_CC_UGT: return "ugt";
  case AIR_CC_UGE: return "uge";
  default: return NULL;
  }
}

static const char *llvm_fcmp_pred(int cc) {
  switch ((AirCc)cc) {
  case AIR_CC_EQ:  return "oeq";
  case AIR_CC_NE:  return "une";
  case AIR_CC_SLT: return "olt";
  case AIR_CC_SLE: return "ole";
  case AIR_CC_SGT: return "ogt";
  case AIR_CC_SGE: return "oge";
  default: return NULL;
  }
}

static void lb_coerce_to_i64(AirLlvmBuf *b, unsigned dst_tmp, unsigned src_id,
                             AirType src_t) {
  if (src_t == AIR_F64) {
    lb_printf(b, "  %%ci%u = bitcast double %%v%u to i64\n", dst_tmp, src_id);
  } else if (src_t == AIR_F32) {
    lb_printf(b, "  %%cif%u = bitcast float %%v%u to i32\n"
                 "  %%ci%u = zext i32 %%cif%u to i64\n",
              dst_tmp, src_id, dst_tmp, dst_tmp);
  } else {
    lb_printf(b, "  %%ci%u = add i64 %%v%u, 0\n", dst_tmp, src_id);
  }
}

static void lb_coerce_to_f64(AirLlvmBuf *b, unsigned dst_tmp, unsigned src_id,
                             AirType src_t) {
  if (src_t == AIR_F64) {
    lb_printf(b, "  %%cf%u = fadd double %%v%u, -0.0\n", dst_tmp, src_id);
  } else if (src_t == AIR_F32) {
    lb_printf(b, "  %%cf%u = fpext float %%v%u to double\n", dst_tmp, src_id);
  } else {
    lb_printf(b, "  %%cf%u = bitcast i64 %%v%u to double\n", dst_tmp, src_id);
  }
}

static void lb_coerce_to_f32(AirLlvmBuf *b, unsigned dst_tmp, unsigned src_id,
                             AirType src_t) {
  if (src_t == AIR_F32) {
    lb_printf(b, "  %%cf%u = fadd float %%v%u, -0.0\n", dst_tmp, src_id);
  } else if (src_t == AIR_F64) {
    lb_printf(b, "  %%cf%u = fptrunc double %%v%u to float\n", dst_tmp, src_id);
  } else {
    lb_printf(b, "  %%cft%u = trunc i64 %%v%u to i32\n"
                 "  %%cf%u = bitcast i32 %%cft%u to float\n",
              dst_tmp, src_id, dst_tmp, dst_tmp);
  }
}

const char *air_emit_llvm_fn_str(char **out_str, size_t *out_len,
                                 const AirFunction *f,
                                 const AirLlvmOptions *opts,
                                 const AirLlvmCallbacks *cb) {
  if (!out_str || !out_len || !f || !opts || !opts->fn_name || !llvm_valid_ident(opts->fn_name))
    return "invalid arguments";
  if (opts->is_internal < 0 || opts->is_internal > 1 ||
      opts->no_red_zone < 0 || opts->no_red_zone > 1 ||
      opts->tls_fs_segment < 0 || opts->tls_fs_segment > 1 ||
      opts->win64_cc < 0 || opts->win64_cc > 1 ||
      opts->tls_aarch64_x28 < 0 || opts->tls_aarch64_x28 > 1)
    return "invalid LLVM option flag (expected 0 or 1)";
  if (!f->nb || !f->nv) return "empty function";
  if (f->npins && f->nasms) return "pinned registers with inline asm";
  if (f->bc_fail_fn) return "bounds check";
  if (f->sysv_ret_abi || f->param_stack) return "aggregate ABI";
  if (f->argc > 64) return "too many parameters";

  for (unsigned i = 0; i < f->nvars; ++i) {
    if (f->vars[i].type == AIR_V128) return "v128 virtual slot";
  }
  for (unsigned i = 0; i < f->nv; ++i) {
    if (f->v[i].type == AIR_V128) return "v128 value";
  }

  AirLlvmBuf buf = {0};
  const char *err = NULL;
  unsigned tmp_seq = 0;

  /* Function header */
  lb_printf(&buf, "define %s%s%s @%s(",
            opts->is_internal ? "internal " : "dso_local ",
            opts->win64_cc ? "win64cc " : "",
            f->ret_f64 ? "double" : "i64",
            opts->fn_name);
  for (unsigned i = 0; i < f->argc; ++i) {
    int is_f64 = f->param_f64 && f->param_f64[i];
    lb_printf(&buf, "%s%s %%p%u", i ? ", " : "", is_f64 ? "double" : "i64", i);
  }
  lb_printf(&buf, ") \"frame-pointer\"=\"all\"%s%s {\nentry:\n",
            opts->no_red_zone ? " noredzone" : "",
            opts->tls_aarch64_x28 ? " \"target-features\"=\"+reserve-x28\"" : "");

  /* Logical frame alloca: covers [-frame_size .. +neg_span + 16 + extra_frame]. */
  int64_t frame_neg = f->frame_size > 0 ? (int64_t)f->frame_size : 0;
  int64_t frame_pos = (int64_t)(f->neg_span > 0 ? f->neg_span : 0) + 16 +
                      (int64_t)(f->extra_frame > 0 ? f->extra_frame : 0) + 64;
  int64_t frame_total = frame_neg + frame_pos;
  if (frame_total < 16) frame_total = 16;
  lb_printf(&buf, "  %%frame = alloca [%lld x i8], align 16\n",
            (long long)frame_total);

  /* Virtual slot allocas */
  for (unsigned s = 0; s < f->nvars; ++s) {
    const char *st = llvm_val_type(f->vars[s].type);
    lb_printf(&buf, "  %%s%u = alloca %s, align 8\n", s, st);
    if (llvm_is_f64_type(f->vars[s].type))
      lb_printf(&buf, "  store double 0.0, ptr %%s%u, align 8\n", s);
    else if (llvm_is_f32_type(f->vars[s].type))
      lb_printf(&buf, "  store float 0.0, ptr %%s%u, align 4\n", s);
    else
      lb_printf(&buf, "  store i64 0, ptr %%s%u, align 8\n", s);
  }
  /* Pinned-register local allocas (HolyC `reg` variables; promoted to SSA by LLVM). */
  for (int p = 0; p < f->npins; ++p) {
    lb_printf(&buf, "  %%pin%d = alloca i64, align 8\n"
                    "  store i64 0, ptr %%pin%d, align 8\n",
              p, p);
  }
  lb_printf(&buf, "  br label %%b0\n");

  /* Track whether each AIR value has been defined in its block (for sanity). */
  for (unsigned k = 0; k < f->nb && !err && !buf.oom; ++k) {
    const AirBlock *blk = &f->block[k];
    char cur_bb[32];
    snprintf(cur_bb, sizeof cur_bb, "b%u", k);
    lb_printf(&buf, "b%u:\n", k);
    for (unsigned i = blk->start; i < blk->end && !err && !buf.oom; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      AirType vt = v->type;

      switch (v->op) {
      case AIR_ARG: {
        unsigned idx = (unsigned)v->imm;
        if (idx >= f->argc) { err = "arg index out of range"; break; }
        int param_f64 = f->param_f64 && f->param_f64[idx];
        if (vt == AIR_F64) {
          if (param_f64)
            lb_printf(&buf, "  %%v%u = fadd double %%p%u, -0.0\n", i, idx);
          else
            lb_printf(&buf, "  %%v%u = bitcast i64 %%p%u to double\n", i, idx);
        } else if (vt == AIR_F32) {
          if (param_f64) {
            lb_printf(&buf, "  %%v%u = fptrunc double %%p%u to float\n", i, idx);
          } else {
            lb_printf(&buf, "  %%at%u = trunc i64 %%p%u to i32\n"
                            "  %%v%u = bitcast i32 %%at%u to float\n",
                      i, idx, i, i);
          }
        } else {
          if (param_f64)
            lb_printf(&buf, "  %%v%u = bitcast double %%p%u to i64\n", i, idx);
          else
            lb_printf(&buf, "  %%v%u = add i64 %%p%u, 0\n", i, idx);
        }
        break;
      }
      case AIR_IMM: {
        if (vt == AIR_F64) {
          lb_printf(&buf, "  %%v%u = bitcast i64 %llu to double\n",
                    i, (unsigned long long)v->imm);
        } else if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = bitcast i32 %u to float\n",
                    i, (unsigned)(v->imm & 0xffffffffu));
        } else {
          lb_printf(&buf, "  %%v%u = add i64 0, %llu\n",
                    i, (unsigned long long)v->imm);
        }
        break;
      }
      case AIR_COPY: {
        AirType at = f->v[v->a].type;
        if (vt == AIR_F64) {
          if (at == AIR_F64)
            lb_printf(&buf, "  %%v%u = fadd double %%v%u, -0.0\n", i, v->a);
          else if (at == AIR_F32)
            lb_printf(&buf, "  %%v%u = fpext float %%v%u to double\n", i, v->a);
          else
            lb_printf(&buf, "  %%v%u = bitcast i64 %%v%u to double\n", i, v->a);
        } else if (vt == AIR_F32) {
          if (at == AIR_F32)
            lb_printf(&buf, "  %%v%u = fadd float %%v%u, -0.0\n", i, v->a);
          else if (at == AIR_F64)
            lb_printf(&buf, "  %%v%u = fptrunc double %%v%u to float\n", i, v->a);
          else {
            lb_printf(&buf, "  %%ct%u = trunc i64 %%v%u to i32\n"
                            "  %%v%u = bitcast i32 %%ct%u to float\n",
                      i, v->a, i, i);
          }
        } else {
          if (at == AIR_F64)
            lb_printf(&buf, "  %%v%u = bitcast double %%v%u to i64\n", i, v->a);
          else if (at == AIR_F32) {
            lb_printf(&buf, "  %%ct%u = bitcast float %%v%u to i32\n"
                            "  %%v%u = zext i32 %%ct%u to i64\n",
                      i, v->a, i, i);
          } else {
            lb_printf(&buf, "  %%v%u = add i64 %%v%u, 0\n", i, v->a);
          }
        }
        break;
      }
      case AIR_VGET: {
        unsigned s = (unsigned)v->imm;
        if (s >= f->nvars) { err = "vget out of range"; break; }
        AirType st = f->vars[s].type;
        if (vt == st) {
          lb_printf(&buf, "  %%v%u = load %s, ptr %%s%u, align 8\n",
                    i, llvm_val_type(st), s);
        } else if (vt == AIR_F64 && !llvm_is_float_type(st)) {
          lb_printf(&buf, "  %%vg%u = load i64, ptr %%s%u, align 8\n"
                          "  %%v%u = bitcast i64 %%vg%u to double\n",
                    i, s, i, i);
        } else if (!llvm_is_float_type(vt) && st == AIR_F64) {
          lb_printf(&buf, "  %%vg%u = load double, ptr %%s%u, align 8\n"
                          "  %%v%u = bitcast double %%vg%u to i64\n",
                    i, s, i, i);
        } else {
          err = "vget type mismatch";
        }
        break;
      }
      case AIR_VSET: {
        unsigned s = (unsigned)v->imm;
        if (s >= f->nvars) { err = "vset out of range"; break; }
        AirType st = f->vars[s].type;
        AirType at = f->v[v->a].type;
        if (st == at) {
          lb_printf(&buf, "  store %s %%v%u, ptr %%s%u, align 8\n",
                    llvm_val_type(st), v->a, s);
        } else if (st == AIR_F64) {
          unsigned t = ++tmp_seq;
          lb_coerce_to_f64(&buf, t, v->a, at);
          lb_printf(&buf, "  store double %%cf%u, ptr %%s%u, align 8\n", t, s);
        } else if (!llvm_is_float_type(st)) {
          unsigned t = ++tmp_seq;
          lb_coerce_to_i64(&buf, t, v->a, at);
          lb_printf(&buf, "  store i64 %%ci%u, ptr %%s%u, align 8\n", t, s);
        } else {
          err = "vset type mismatch";
        }
        break;
      }
      case AIR_FRAME_ADDR: {
        int64_t off = (int64_t)v->imm + frame_neg;
        if (off < 0 || off >= frame_total) { err = "frame_addr out of range"; break; }
        lb_printf(&buf, "  %%fp%u = getelementptr i8, ptr %%frame, i64 %lld\n"
                        "  %%v%u = ptrtoint ptr %%fp%u to i64\n",
                  i, (long long)off, i, i);
        break;
      }
      case AIR_PIN_GET: {
        int pin_idx = -1;
        for (int p = 0; p < f->npins; ++p) {
          if (f->pin_regs[p] == v->aux) { pin_idx = p; break; }
        }
        if (pin_idx < 0) { err = "pin_get out of range"; break; }
        if (vt == AIR_F64) {
          lb_printf(&buf, "  %%pg%u = load i64, ptr %%pin%d, align 8\n"
                          "  %%v%u = bitcast i64 %%pg%u to double\n",
                    i, pin_idx, i, i);
        } else {
          lb_printf(&buf, "  %%v%u = load i64, ptr %%pin%d, align 8\n", i, pin_idx);
        }
        break;
      }
      case AIR_PIN_SET: {
        int pin_idx = -1;
        for (int p = 0; p < f->npins; ++p) {
          if (f->pin_regs[p] == v->aux) { pin_idx = p; break; }
        }
        if (pin_idx < 0) { err = "pin_set out of range"; break; }
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  store i64 %%ci%u, ptr %%pin%d, align 8\n", ta, pin_idx);
        break;
      }
      case AIR_PIN_ADDR: {
        int pin_idx = v->aux;
        if (pin_idx < 0 || pin_idx >= f->npins) { err = "pin_addr out of range"; break; }
        lb_printf(&buf, "  %%v%u = ptrtoint ptr %%pin%d to i64\n", i, pin_idx);
        break;
      }
      case AIR_DATA_ADDR:
      case AIR_SHORT_ADDR: {
        if (!cb || !cb->resolve_data) { err = "no data resolver"; break; }
        char sym[192];
        AirLlvmSymKind sk = cb->resolve_data(cb->ctx, v->aux,
                                             v->op == AIR_SHORT_ADDR,
                                             sym, sizeof(sym));
        if (sk == AIR_LLVM_SYM_NONE || !llvm_valid_ident(sym)) {
          err = "unresolved data symbol";
          break;
        }
        if (sk == AIR_LLVM_SYM_SLOT) {
          lb_printf(&buf, "  %%dp%u = load i64, ptr @%s, align 8\n", i, sym);
          if (v->imm)
            lb_printf(&buf, "  %%v%u = add i64 %%dp%u, %llu\n",
                      i, i, (unsigned long long)v->imm);
          else
            lb_printf(&buf, "  %%v%u = add i64 %%dp%u, 0\n", i, i);
        } else {
          if (v->imm) {
            lb_printf(&buf, "  %%dp%u = getelementptr i8, ptr @%s, i64 %lld\n"
                            "  %%v%u = ptrtoint ptr %%dp%u to i64\n",
                      i, sym, (long long)v->imm, i, i);
          } else {
            lb_printf(&buf, "  %%v%u = ptrtoint ptr @%s to i64\n", i, sym);
          }
        }
        break;
      }
      case AIR_ZERO: {
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%z%u = icmp eq i64 %%ci%u, 0\n"
                        "  %%v%u = zext i1 %%z%u to i64\n",
                  i, t, i, i);
        break;
      }
      case AIR_NEG: {
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = sub i64 0, %%ci%u\n", i, t);
        break;
      }
      case AIR_BNOT: {
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = xor i64 %%ci%u, -1\n", i, t);
        break;
      }
      case AIR_SEXT:
      case AIR_ZEXT: {
        unsigned bits = (unsigned)v->aux * 8u;
        if (bits != 8 && bits != 16 && bits != 32) { err = "invalid ext width"; break; }
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%ex%u = trunc i64 %%ci%u to i%u\n"
                        "  %%v%u = %s i%u %%ex%u to i64\n",
                  i, t, bits, i, v->op == AIR_SEXT ? "sext" : "zext", bits, i);
        break;
      }
      case AIR_ADD: case AIR_SUB: case AIR_MUL:
      case AIR_AND: case AIR_OR: case AIR_XOR: {
        const char *op = v->op == AIR_ADD ? "add" :
                         v->op == AIR_SUB ? "sub" :
                         v->op == AIR_MUL ? "mul" :
                         v->op == AIR_AND ? "and" :
                         v->op == AIR_OR  ? "or"  : "xor";
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%v%u = %s i64 %%ci%u, %%ci%u\n", i, op, ta, tb);
        break;
      }
      case AIR_UMULHI: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%ua%u = zext i64 %%ci%u to i128\n"
                        "  %%ub%u = zext i64 %%ci%u to i128\n"
                        "  %%um%u = mul i128 %%ua%u, %%ub%u\n"
                        "  %%us%u = lshr i128 %%um%u, 64\n"
                        "  %%v%u = trunc i128 %%us%u to i64\n",
                  i, ta, i, tb, i, i, i, i, i, i, i);
        break;
      }
      case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: {
        const char *op = v->op == AIR_SDIV ? "sdiv" :
                         v->op == AIR_UDIV ? "udiv" :
                         v->op == AIR_SMOD ? "srem" : "urem";
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%v%u = %s i64 %%ci%u, %%ci%u\n", i, op, ta, tb);
        break;
      }
      case AIR_SHL: case AIR_SHR: case AIR_SAR: {
        const char *op = v->op == AIR_SHL ? "shl" :
                         v->op == AIR_SHR ? "lshr" : "ashr";
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%sm%u = and i64 %%ci%u, 63\n"
                        "  %%v%u = %s i64 %%ci%u, %%sm%u\n",
                  i, tb, i, op, ta, i);
        break;
      }
      case AIR_ICMP: {
        const char *pred = llvm_icmp_pred(v->aux);
        if (!pred) { err = "invalid icmp predicate"; break; }
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%ic%u = icmp %s i64 %%ci%u, %%ci%u\n"
                        "  %%v%u = zext i1 %%ic%u to i64\n",
                  i, pred, ta, tb, i, i);
        break;
      }
      case AIR_SELECT: {
        unsigned tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, tc, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%sc%u = icmp ne i64 %%ci%u, 0\n", i, tc);
        if (vt == AIR_F64) {
          unsigned tb = ++tmp_seq, td = ++tmp_seq;
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_f64(&buf, td, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = select i1 %%sc%u, double %%cf%u, double %%cf%u\n",
                    i, i, tb, td);
        } else if (vt == AIR_F32) {
          unsigned tb = ++tmp_seq, td = ++tmp_seq;
          lb_coerce_to_f32(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_f32(&buf, td, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = select i1 %%sc%u, float %%cf%u, float %%cf%u\n",
                    i, i, tb, td);
        } else {
          unsigned tb = ++tmp_seq, td = ++tmp_seq;
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_i64(&buf, td, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = select i1 %%sc%u, i64 %%ci%u, i64 %%ci%u\n",
                    i, i, tb, td);
        }
        break;
      }
      case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: {
        const char *op = v->op == AIR_FADD ? "fadd" :
                         v->op == AIR_FSUB ? "fsub" :
                         v->op == AIR_FMUL ? "fmul" : "fdiv";
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = %s float %%v%u, %%v%u\n", i, op, v->a, v->b);
        } else {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%v%u = %s double %%cf%u, %%cf%u\n", i, op, ta, tb);
        }
        break;
      }
      case AIR_FNEG: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = fneg float %%v%u\n", i, v->a);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = fneg double %%cf%u\n", i, ta);
        }
        break;
      }
      case AIR_FABS: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = call float @llvm.fabs.f32(float %%v%u)\n", i, v->a);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = call double @llvm.fabs.f64(double %%cf%u)\n", i, ta);
        }
        break;
      }
      case AIR_FSQRT: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = call float @llvm.sqrt.f32(float %%v%u)\n", i, v->a);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = call double @llvm.sqrt.f64(double %%cf%u)\n", i, ta);
        }
        break;
      }
      case AIR_FCMP: {
        const char *pred = llvm_fcmp_pred(v->aux);
        if (!pred) { err = "invalid fcmp predicate"; break; }
        if (f->v[v->a].type == AIR_F32 && f->v[v->b].type == AIR_F32) {
          lb_printf(&buf, "  %%fc%u = fcmp %s float %%v%u, %%v%u\n"
                          "  %%v%u = zext i1 %%fc%u to i64\n",
                    i, pred, v->a, v->b, i, i);
        } else {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%fc%u = fcmp %s double %%cf%u, %%cf%u\n"
                          "  %%v%u = zext i1 %%fc%u to i64\n",
                    i, pred, ta, tb, i, i);
        }
        break;
      }
      case AIR_I2F:
      case AIR_U2F: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = %s i64 %%ci%u to %s\n",
                  i, v->op == AIR_I2F ? "sitofp" : "uitofp", ta,
                  vt == AIR_F32 ? "float" : "double");
        break;
      }
      case AIR_F2I:
      case AIR_F2U: {
        const char *fn = v->op == AIR_F2I ? "llvm.fptosi.sat.i64.f64"
                                          : "llvm.fptoui.sat.i64.f64";
        unsigned ta = ++tmp_seq;
        lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = call i64 @%s(double %%cf%u)\n", i, fn, ta);
        break;
      }
      case AIR_FCONVERT: {
        AirType at = f->v[v->a].type;
        if (at == AIR_F32 && vt == AIR_F64)
          lb_printf(&buf, "  %%v%u = fpext float %%v%u to double\n", i, v->a);
        else if (at == AIR_F64 && vt == AIR_F32)
          lb_printf(&buf, "  %%v%u = fptrunc double %%v%u to float\n", i, v->a);
        else
          err = "unsupported fconvert";
        break;
      }
      case AIR_BITCAST_I2F: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%bf%u = trunc i64 %%ci%u to i32\n"
                          "  %%v%u = bitcast i32 %%bf%u to float\n",
                    i, ta, i, i);
        } else {
          lb_printf(&buf, "  %%v%u = bitcast i64 %%ci%u to double\n", i, ta);
        }
        break;
      }
      case AIR_BITCAST_F2I: {
        if (f->v[v->a].type == AIR_F32) {
          lb_printf(&buf, "  %%bf%u = bitcast float %%v%u to i32\n"
                          "  %%v%u = zext i32 %%bf%u to i64\n",
                    i, v->a, i, i);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = bitcast double %%cf%u to i64\n", i, ta);
        }
        break;
      }
      case AIR_LOAD: {
        unsigned width = (unsigned)v->aux & 15u;
        int is_signed = ((unsigned)v->aux & 16u) != 0;
        int is_fp = ((unsigned)v->aux & 32u) != 0;
        int is_vol = ((unsigned)v->aux & 64u) != 0;
        if (width != 1 && width != 2 && width != 4 && width != 8) {
          err = "invalid load width";
          break;
        }
        char lp_name[32];
        uint64_t relative;
        int from_frame = 0;
        if (f->v[v->a].op == AIR_FRAME_ADDR) {
          snprintf(lp_name, sizeof lp_name, "%%fp%u", v->a);
          from_frame = 1;
        } else if (f->v[v->a].op == AIR_PIN_ADDR) {
          snprintf(lp_name, sizeof lp_name, "%%pin%u", (unsigned)f->v[v->a].aux);
        } else if (!is_vol && llvm_const_frame_access(f, v->a, (uint64_t)frame_neg,
                                                    (uint64_t)frame_total, width, &relative)) {
          lb_printf(&buf, "  %%lp%u = getelementptr i8, ptr %%frame, i64 %llu\n",
                    i, (unsigned long long)relative);
          snprintf(lp_name, sizeof lp_name, "%%lp%u", i);
          from_frame = 1;
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%lp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
          snprintf(lp_name, sizeof lp_name, "%%lp%u", i);
        }
        const char *vol = is_vol ? "volatile " : "";
        const char *lreg = from_frame ? "lfr" : "v";
        if (is_fp && width == 8) {
          if (vt == AIR_F64)
            lb_printf(&buf, "  %%%s%u = load %sdouble, ptr %s, align 1\n", lreg, i, vol, lp_name);
          else
            lb_printf(&buf, "  %%%s%u = load %si64, ptr %s, align 1\n", lreg, i, vol, lp_name);
        } else if (is_fp && width == 4) {
          if (vt == AIR_F32)
            lb_printf(&buf, "  %%%s%u = load %sfloat, ptr %s, align 1\n", lreg, i, vol, lp_name);
          else if (vt == AIR_F64) {
            lb_printf(&buf, "  %%lf%u = load %sfloat, ptr %s, align 1\n"
                            "  %%%s%u = fpext float %%lf%u to double\n",
                      i, vol, lp_name, lreg, i, i);
          } else {
            lb_printf(&buf, "  %%li%u = load %si32, ptr %s, align 1\n"
                            "  %%%s%u = zext i32 %%li%u to i64\n",
                      i, vol, lp_name, lreg, i, i);
          }
        } else if (width == 8) {
          if (vt == AIR_F64)
            lb_printf(&buf, "  %%%s%u = load %sdouble, ptr %s, align 1\n", lreg, i, vol, lp_name);
          else
            lb_printf(&buf, "  %%%s%u = load %si64, ptr %s, align 1\n", lreg, i, vol, lp_name);
        } else {
          unsigned bits = width * 8u;
          lb_printf(&buf, "  %%lw%u = load %si%u, ptr %s, align 1\n"
                          "  %%%s%u = %s i%u %%lw%u to i64\n",
                    i, vol, bits, lp_name, lreg, i, is_signed ? "sext" : "zext", bits, i);
        }
        if (from_frame) {
          const char *ft = llvm_val_type(vt);
          lb_printf(&buf, "  %%v%u = freeze %s %%lfr%u\n", i, ft, i);
        }
        break;
      }
      case AIR_STORE: {
        unsigned width = (unsigned)v->aux & 15u;
        int is_fp = ((unsigned)v->aux & 32u) != 0;
        int is_vol = ((unsigned)v->aux & 64u) != 0;
        if (width != 1 && width != 2 && width != 4 && width != 8) {
          err = "invalid store width";
          break;
        }
        char sp_name[32];
        uint64_t relative;
        if (f->v[v->a].op == AIR_FRAME_ADDR) {
          snprintf(sp_name, sizeof sp_name, "%%fp%u", v->a);
        } else if (f->v[v->a].op == AIR_PIN_ADDR) {
          snprintf(sp_name, sizeof sp_name, "%%pin%u", (unsigned)f->v[v->a].aux);
        } else if (!is_vol && llvm_const_frame_access(f, v->a, (uint64_t)frame_neg,
                                                    (uint64_t)frame_total, width, &relative)) {
          lb_printf(&buf, "  %%sp%u = getelementptr i8, ptr %%frame, i64 %llu\n",
                    i, (unsigned long long)relative);
          snprintf(sp_name, sizeof sp_name, "%%sp%u", i);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%sp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
          snprintf(sp_name, sizeof sp_name, "%%sp%u", i);
        }
        const char *vol = is_vol ? "volatile " : "";
        if (is_fp && width == 8) {
          unsigned tb = ++tmp_seq;
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  store %sdouble %%cf%u, ptr %s, align 1\n", vol, tb, sp_name);
        } else if (is_fp && width == 4) {
          if (f->v[v->b].type == AIR_F32) {
            lb_printf(&buf, "  store %sfloat %%v%u, ptr %s, align 1\n", vol, v->b, sp_name);
          } else if (f->v[v->b].type == AIR_F64) {
            lb_printf(&buf, "  %%sf%u = fptrunc double %%v%u to float\n"
                            "  store %sfloat %%sf%u, ptr %s, align 1\n",
                      i, v->b, vol, i, sp_name);
          } else {
            lb_printf(&buf, "  %%si%u = trunc i64 %%v%u to i32\n"
                            "  store %si32 %%si%u, ptr %s, align 1\n",
                      i, v->b, vol, i, sp_name);
          }
        } else if (width == 8) {
          unsigned tb = ++tmp_seq;
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  store %si64 %%ci%u, ptr %s, align 1\n", vol, tb, sp_name);
        } else {
          unsigned bits = width * 8u;
          unsigned tb = ++tmp_seq;
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%sw%u = trunc i64 %%ci%u to i%u\n"
                          "  store %si%u %%sw%u, ptr %s, align 1\n",
                    i, tb, bits, vol, bits, i, sp_name);
        }
        break;
      }
      case AIR_SEG_LOAD: {
        if (opts->tls_aarch64_x28) {
          lb_printf(&buf,
                    "  %%v%u = call i64 asm \"ldr $0, [x28, #$1]\", \"=r,i\"(i64 %llu)\n",
                    i, (unsigned long long)v->imm);
        } else {
          unsigned as = opts->tls_fs_segment ? 257u : 256u;
          lb_printf(&buf, "  %%sg%u = inttoptr i64 %llu to ptr addrspace(%u)\n"
                          "  %%v%u = load i64, ptr addrspace(%u) %%sg%u, align 8\n",
                    i, (unsigned long long)v->imm, as, i, as, i);
        }
        break;
      }
      case AIR_MEMCPY_SMALL: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%md%u = inttoptr i64 %%ci%u to ptr\n"
                        "  %%ms%u = inttoptr i64 %%ci%u to ptr\n"
                        "  call void @llvm.memmove.p0.p0.i64(ptr %%md%u, ptr %%ms%u, i64 %llu, i1 false)\n"
                        "  %%v%u = add i64 %%ci%u, 0\n",
                  i, ta, i, tb, i, i, (unsigned long long)v->imm, i, ta);
        break;
      }
      case AIR_MEMSET_SMALL: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%md%u = inttoptr i64 %%ci%u to ptr\n"
                        "  call void @llvm.memset.p0.i64(ptr %%md%u, i8 %u, i64 %llu, i1 false)\n"
                        "  %%v%u = add i64 %%ci%u, 0\n",
                  i, ta, i, (unsigned)(v->aux & 0xff), (unsigned long long)v->imm, i, ta);
        break;
      }
      case AIR_ATOMIC_RMW: {
        AirRmw rmw = air_rmw_decode(v->aux);
        if (!air_rmw_op_valid(rmw.op) || !air_rmw_width_valid(rmw.bytes)) {
          err = "invalid atomic_rmw";
          break;
        }
        const char *aop = rmw.op == AIR_RMW_ADD ? "add" :
                          rmw.op == AIR_RMW_SUB ? "sub" :
                          rmw.op == AIR_RMW_AND ? "and" :
                          rmw.op == AIR_RMW_OR  ? "or"  : "xor";
        unsigned bits = rmw.bytes * 8u;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%ap%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%v%u = atomicrmw %s ptr %%ap%u, i64 %%ci%u seq_cst, align 8\n",
                    i, aop, i, tb);
        } else {
          lb_printf(&buf, "  %%av%u = trunc i64 %%ci%u to i%u\n"
                          "  %%ao%u = atomicrmw %s ptr %%ap%u, i%u %%av%u seq_cst, align %u\n"
                          "  %%v%u = %s i%u %%ao%u to i64\n",
                    i, tb, bits, i, aop, i, bits, i, rmw.bytes,
                    i, rmw.signed_old ? "sext" : "zext", bits, i);
        }
        break;
      }
      case AIR_ATOMIC_CAS: {
        unsigned bytes = (unsigned)v->aux;
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) {
          err = "invalid atomic_cas width";
          break;
        }
        unsigned bits = bytes * 8u;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf, "  %%cp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%cr%u = cmpxchg ptr %%cp%u, i64 %%ci%u, i64 %%ci%u seq_cst seq_cst, align 8\n"
                          "  %%v%u = extractvalue { i64, i1 } %%cr%u, 0\n",
                    i, i, tb, tc, i, i);
        } else {
          lb_printf(&buf, "  %%ce%u = trunc i64 %%ci%u to i%u\n"
                          "  %%cn%u = trunc i64 %%ci%u to i%u\n"
                          "  %%cr%u = cmpxchg ptr %%cp%u, i%u %%ce%u, i%u %%cn%u seq_cst seq_cst, align %u\n"
                          "  %%co%u = extractvalue { i%u, i1 } %%cr%u, 0\n"
                          "  %%v%u = zext i%u %%co%u to i64\n",
                    i, tb, bits, i, tc, bits, i, i, bits, i, bits, i, bytes,
                    i, bits, i, i, bits, i);
        }
        break;
      }
      case AIR_X64_ATOMIC_LOAD: {
        unsigned bytes = (unsigned)v->aux & 15u;
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) {
          err = "invalid atomic_load width";
          break;
        }
        unsigned bits = bytes * 8u;
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%alp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%v%u = load atomic i64, ptr %%alp%u seq_cst, align 8\n", i, i);
        } else {
          lb_printf(&buf, "  %%alv%u = load atomic i%u, ptr %%alp%u seq_cst, align %u\n"
                          "  %%v%u = zext i%u %%alv%u to i64\n",
                    i, bits, i, bytes, i, bits, i);
        }
        break;
      }
      case AIR_X64_ATOMIC_EXCHANGE: {
        unsigned bytes = (unsigned)v->aux & 15u;
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) {
          err = "invalid atomic_xchg width";
          break;
        }
        unsigned bits = bytes * 8u;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%axp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%v%u = atomicrmw xchg ptr %%axp%u, i64 %%ci%u seq_cst, align 8\n",
                    i, i, tb);
        } else {
          lb_printf(&buf, "  %%axv%u = trunc i64 %%ci%u to i%u\n"
                          "  %%axo%u = atomicrmw xchg ptr %%axp%u, i%u %%axv%u seq_cst, align %u\n"
                          "  %%v%u = zext i%u %%axo%u to i64\n",
                    i, tb, bits, i, i, bits, i, bytes, i, bits, i);
        }
        break;
      }
      case AIR_FMA: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = call float @llvm.fma.f32(float %%v%u, float %%v%u, float %%v%u)\n",
                    i, v->a, v->b, v->c);
        } else {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_f64(&buf, tc, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = call double @llvm.fma.f64(double %%cf%u, double %%cf%u, double %%cf%u)\n",
                    i, ta, tb, tc);
        }
        break;
      }
      case AIR_BITOP: {
        int bop = (v->aux >> 1) & 3;
        int locked = v->aux & 1;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%bbo%u = ashr i64 %%ci%u, 3\n"
                        "  %%bbp%u = inttoptr i64 %%ci%u to ptr\n"
                        "  %%bp%u = getelementptr i8, ptr %%bbp%u, i64 %%bbo%u\n"
                        "  %%bbi%u = and i64 %%ci%u, 7\n"
                        "  %%bi8_%u = trunc i64 %%bbi%u to i8\n"
                        "  %%bmk%u = shl i8 1, %%bi8_%u\n",
                  i, tb, i, ta, i, i, i, i, tb, i, i, i, i);
        if (bop == 0) {
          if (locked)
            lb_printf(&buf, "  %%bol%u = load atomic i8, ptr %%bp%u seq_cst, align 1\n", i, i);
          else
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n", i, i);
        } else if (bop == 1) {
          if (locked) {
            lb_printf(&buf, "  %%bol%u = atomicrmw or ptr %%bp%u, i8 %%bmk%u seq_cst, align 1\n", i, i, i);
          } else {
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n"
                            "  %%bnw%u = or i8 %%bol%u, %%bmk%u\n"
                            "  store i8 %%bnw%u, ptr %%bp%u, align 1\n",
                      i, i, i, i, i, i, i);
          }
        } else if (bop == 2) {
          lb_printf(&buf, "  %%bnm%u = xor i8 %%bmk%u, -1\n", i, i);
          if (locked) {
            lb_printf(&buf, "  %%bol%u = atomicrmw and ptr %%bp%u, i8 %%bnm%u seq_cst, align 1\n", i, i, i);
          } else {
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n"
                            "  %%bnw%u = and i8 %%bol%u, %%bnm%u\n"
                            "  store i8 %%bnw%u, ptr %%bp%u, align 1\n",
                      i, i, i, i, i, i, i);
          }
        } else {
          if (locked) {
            lb_printf(&buf, "  %%bol%u = atomicrmw xor ptr %%bp%u, i8 %%bmk%u seq_cst, align 1\n", i, i, i);
          } else {
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n"
                            "  %%bnw%u = xor i8 %%bol%u, %%bmk%u\n"
                            "  store i8 %%bnw%u, ptr %%bp%u, align 1\n",
                      i, i, i, i, i, i, i);
          }
        }
        lb_printf(&buf, "  %%bsh%u = lshr i8 %%bol%u, %%bi8_%u\n"
                        "  %%br1_%u = and i8 %%bsh%u, 1\n"
                        "  %%v%u = zext i8 %%br1_%u to i64\n",
                  i, i, i, i, i, i, i);
        break;
      }
      case AIR_STRLEN: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf,
                  "  %%slp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%sl_loop%u\n"
                  "sl_loop%u:\n"
                  "  %%sli%u = phi i64 [ 0, %%%s ], [ %%sln%u, %%sl_loop%u ]\n"
                  "  %%slq%u = getelementptr inbounds i8, ptr %%slp%u, i64 %%sli%u\n"
                  "  %%slc%u = load i8, ptr %%slq%u, align 1\n"
                  "  %%slz%u = icmp eq i8 %%slc%u, 0\n"
                  "  %%sln%u = add i64 %%sli%u, 1\n"
                  "  br i1 %%slz%u, label %%sl_done%u, label %%sl_loop%u\n"
                  "sl_done%u:\n"
                  "  %%v%u = add i64 %%sli%u, 0\n",
                  i, ta, i, i, i, cur_bb, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "sl_done%u", i);
        break;
      }
      case AIR_MEMCHR: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf,
                  "  %%mcp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%mcn%u = trunc i64 %%ci%u to i8\n"
                  "  %%mcz%u = icmp sle i64 %%ci%u, 0\n"
                  "  br i1 %%mcz%u, label %%mc_done%u, label %%mc_loop%u\n"
                  "mc_loop%u:\n"
                  "  %%mci%u = phi i64 [ 0, %%%s ], [ %%mcx%u, %%mc_next%u ]\n"
                  "  %%mcq%u = getelementptr inbounds i8, ptr %%mcp%u, i64 %%mci%u\n"
                  "  %%mcc%u = load i8, ptr %%mcq%u, align 1\n"
                  "  %%mcm%u = icmp eq i8 %%mcc%u, %%mcn%u\n"
                  "  br i1 %%mcm%u, label %%mc_hit%u, label %%mc_next%u\n"
                  "mc_next%u:\n"
                  "  %%mcx%u = add i64 %%mci%u, 1\n"
                  "  %%mcd%u = icmp ult i64 %%mcx%u, %%ci%u\n"
                  "  br i1 %%mcd%u, label %%mc_loop%u, label %%mc_done%u\n"
                  "mc_hit%u:\n"
                  "  %%mch%u = ptrtoint ptr %%mcq%u to i64\n"
                  "  br label %%mc_done%u\n"
                  "mc_done%u:\n"
                  "  %%v%u = phi i64 [ 0, %%%s ], [ 0, %%mc_next%u ], [ %%mch%u, %%mc_hit%u ]\n",
                  i, ta, i, tb, i, tc, i, i, i,
                  i, i, cur_bb, i, i, i, i, i, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, tc, i, i, i,
                  i, i, i, i,
                  i, i, cur_bb, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "mc_done%u", i);
        break;
      }
      case AIR_MEMCMP_SMALL: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        uint64_t n = v->imm;
        if (n == 0 || n > 128) { err = "invalid memcmp_small size"; break; }
        lb_printf(&buf,
                  "  %%cml%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%cmr%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%cm_loop%u\n"
                  "cm_loop%u:\n"
                  "  %%cmi%u = phi i64 [ 0, %%%s ], [ %%cmx%u, %%cm_next%u ]\n"
                  "  %%cma%u = getelementptr inbounds i8, ptr %%cml%u, i64 %%cmi%u\n"
                  "  %%cmb%u = getelementptr inbounds i8, ptr %%cmr%u, i64 %%cmi%u\n"
                  "  %%cmva%u = load i8, ptr %%cma%u, align 1\n"
                  "  %%cmvb%u = load i8, ptr %%cmb%u, align 1\n"
                  "  %%cmeq%u = icmp eq i8 %%cmva%u, %%cmvb%u\n"
                  "  br i1 %%cmeq%u, label %%cm_next%u, label %%cm_done%u\n"
                  "cm_next%u:\n"
                  "  %%cmx%u = add i64 %%cmi%u, 1\n"
                  "  %%cmd%u = icmp ult i64 %%cmx%u, %llu\n"
                  "  br i1 %%cmd%u, label %%cm_loop%u, label %%cm_done%u\n"
                  "cm_done%u:\n"
                  "  %%v%u = phi i64 [ 0, %%cm_loop%u ], [ 1, %%cm_next%u ]\n",
                  i, ta, i, tb, i,
                  i, i, cur_bb, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, (unsigned long long)n, i, i, i,
                  i, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "cm_done%u", i);
        break;
      }
      case AIR_V128_BIN_MEM: {
        const char *vop = v->aux == 0 ? "and" : v->aux == 1 ? "or" : v->aux == 2 ? "xor" : NULL;
        if (!vop) { err = "invalid v128_bin_mem op"; break; }
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf,
                  "  %%vd%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%vl%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%vr%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%vla%u = load <2 x i64>, ptr %%vl%u, align 1\n"
                  "  %%vrb%u = load <2 x i64>, ptr %%vr%u, align 1\n"
                  "  %%vres%u = %s <2 x i64> %%vla%u, %%vrb%u\n"
                  "  store <2 x i64> %%vres%u, ptr %%vd%u, align 1\n"
                  "  %%v%u = add i64 %%ci%u, 0\n",
                  i, ta, i, tb, i, tc, i, i, i, i, i, vop, i, i, i, i, i, ta);
        break;
      }
      case AIR_X64_ROR_IMM: {
        unsigned width=(unsigned)v->aux>>8,count=(unsigned)v->aux&255;
        unsigned ta=++tmp_seq;
        lb_coerce_to_i64(&buf,ta,v->a,f->v[v->a].type);
        if(width==32){
          lb_printf(&buf,"  %%rotin%u = trunc i64 %%ci%u to i32\n"
                        "  %%rotr%u = lshr i32 %%rotin%u, %u\n"
                        "  %%rotl%u = shl i32 %%rotin%u, %u\n"
                        "  %%rotout%u = or i32 %%rotr%u, %%rotl%u\n"
                        "  %%v%u = zext i32 %%rotout%u to i64\n",
                       i,ta,i,i,count,i,i,32-count,i,i,i,i,i);
        }else{
          lb_printf(&buf,"  %%rotr%u = lshr i64 %%ci%u, %u\n"
                        "  %%rotl%u = shl i64 %%ci%u, %u\n"
                        "  %%v%u = or i64 %%rotr%u, %%rotl%u\n",
                       i,ta,count,i,ta,64-count,i,i,i);
        }
        break;
      }
      case AIR_X64_CTZ:
      case AIR_X64_TZCNT: {
        unsigned bytes = (unsigned)v->aux;
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        if (bytes == 8) {
          lb_printf(&buf, "  %%v%u = call i64 @llvm.cttz.i64(i64 %%ci%u, i1 false)\n", i, ta);
        } else if (bytes == 4) {
          lb_printf(&buf, "  %%ct%u = trunc i64 %%ci%u to i32\n"
                          "  %%cr%u = call i32 @llvm.cttz.i32(i32 %%ct%u, i1 false)\n"
                          "  %%v%u = zext i32 %%cr%u to i64\n",
                    i, ta, i, i, i, i);
        } else if (bytes == 2) {
          lb_printf(&buf, "  %%ct%u = trunc i64 %%ci%u to i16\n"
                          "  %%cr%u = call i16 @llvm.cttz.i16(i16 %%ct%u, i1 false)\n"
                          "  %%v%u = zext i16 %%cr%u to i64\n",
                    i, ta, i, i, i, i);
        } else {
          err = "invalid ctz width";
        }
        break;
      }
      case AIR_X64_BSR32: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%bs%u = trunc i64 %%ci%u to i32\n"
                        "  %%bl%u = call i32 @llvm.ctlz.i32(i32 %%bs%u, i1 true)\n"
                        "  %%br%u = sub i32 31, %%bl%u\n"
                        "  %%v%u = zext i32 %%br%u to i64\n",
                  i, ta, i, i, i, i, i, i);
        break;
      }
      case AIR_X64_BSR64: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%bl%u = call i64 @llvm.ctlz.i64(i64 %%ci%u, i1 true)\n"
                        "  %%v%u = sub i64 63, %%bl%u\n",
                  i, ta, i, i);
        break;
      }
      case AIR_RAW_ASM: {
        if ((unsigned)v->aux >= f->nasms) { err = "raw_asm index out of range"; break; }
        const AirRawAsm *ra = &f->asms[v->aux];
        if (!ra->contract || !ra->bytes || !ra->len || ra->nrelocs ||
            ra->x64_fragment || ra->gpr_inputs || ra->gpr_outputs ||
            ra->gpr_pinned || ra->fpr_pinned) {
          err = "opaque or relocating raw_asm";
          break;
        }
        static const char *const kX64Gpr[16] = {
            "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
            "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
        lb_printf(&buf, "  call void asm sideeffect \".byte ");
        for (unsigned j = 0; j < ra->len; ++j)
          lb_printf(&buf, "%s0x%02x", j ? "," : "", (unsigned)ra->bytes[j]);
        lb_printf(&buf, "\", \"");
        int first_clob = 1;
        for (unsigned r = 0; r < 16; ++r) {
          if (ra->gpr_clobbers & (1u << r)) {
            lb_printf(&buf, "%s~{%s}", first_clob ? "" : ",", kX64Gpr[r]);
            first_clob = 0;
          }
        }
        for (unsigned r = 0; r < 16; ++r) {
          if (ra->fpr_clobbers & (1u << r)) {
            lb_printf(&buf, "%s~{xmm%u}", first_clob ? "" : ",", r);
            first_clob = 0;
          }
        }
        if (ra->flags_written) {
          lb_printf(&buf, "%s~{dirflag},~{fpsr},~{flags}", first_clob ? "" : ",");
          first_clob = 0;
        }
        if (ra->memory) {
          lb_printf(&buf, "%s~{memory}", first_clob ? "" : ",");
          first_clob = 0;
        }
        lb_printf(&buf, "\"()\n");
        break;
      }
      case AIR_X64_PAUSE: {
        lb_printf(&buf, "  call void asm sideeffect \"pause\", \"~{dirflag},~{fpsr},~{flags}\"()\n");
        break;
      }
      case AIR_CALL: {
        if ((unsigned)v->aux >= f->ncalls) { err = "call index out of range"; break; }
        const AirCall *c = &f->calls[v->aux];
        if (c->sysv_ret_abi || c->x64_ms_abi || c->x64_tls_gd) {
          err = "unsupported call ABI";
          break;
        }
        for (unsigned j = 0; j < c->nargs; ++j) {
          if (f->call_args[c->arg_start + j].on_stack.size) {
            err = "aggregate call argument";
            break;
          }
        }
        if (err) break;

        /* Coerce all call arguments into temporaries before the call. */
        unsigned arg_tmps[64];
        if (c->nargs > 64) { err = "too many call arguments"; break; }
        for (unsigned j = 0; j < c->nargs; ++j) {
          const AirCallArg *a = &f->call_args[c->arg_start + j];
          unsigned t = ++tmp_seq;
          arg_tmps[j] = t;
          if (a->is_f64)
            lb_coerce_to_f64(&buf, t, a->val, f->v[a->val].type);
          else
            lb_coerce_to_i64(&buf, t, a->val, f->v[a->val].type);
        }

        char callee_buf[224];
        if (c->is_short) {
          if (!cb || !cb->resolve_call) { err = "no call resolver"; break; }
          char sym[192];
          AirLlvmSymKind sk = cb->resolve_call(cb->ctx, c, sym, sizeof(sym));
          if (sk == AIR_LLVM_SYM_NONE || !llvm_valid_ident(sym)) {
            err = "unresolved call target";
            break;
          }
          if (sk == AIR_LLVM_SYM_SLOT) {
            lb_printf(&buf, "  %%cfn%u = load ptr, ptr @%s, align 8\n", i, sym);
            snprintf(callee_buf, sizeof(callee_buf), "%%cfn%u", i);
          } else {
            snprintf(callee_buf, sizeof(callee_buf), "@%s", sym);
          }
        } else {
          unsigned tf = ++tmp_seq;
          lb_coerce_to_i64(&buf, tf, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%cfn%u = inttoptr i64 %%ci%u to ptr\n", i, tf);
          snprintf(callee_buf, sizeof(callee_buf), "%%cfn%u", i);
        }

        const char *rt = c->ret_f64 ? "double" : "i64";
        int need_cast = (c->ret_f64 && !llvm_is_f64_type(vt)) ||
                        (!c->ret_f64 && llvm_is_f64_type(vt));
        lb_printf(&buf, "  %%%s%u = call %s%s %s(",
                  need_cast ? "cr" : "v", i,
                  opts->win64_cc ? "win64cc " : "", rt, callee_buf);
        for (unsigned j = 0; j < c->nargs; ++j) {
          const AirCallArg *a = &f->call_args[c->arg_start + j];
          lb_printf(&buf, "%s%s %%%s%u", j ? ", " : "",
                    a->is_f64 ? "double" : "i64",
                    a->is_f64 ? "cf" : "ci", arg_tmps[j]);
        }
        int is_ret_twice = 0;
        if (f->has_setjmp) {
          if (!c->is_short) {
            is_ret_twice = 1;
          } else if (strstr(callee_buf, "SetJmp") || strstr(callee_buf, "setjmp") ||
                     strstr(callee_buf, "getcontext") || strstr(callee_buf, "SysTry")) {
            is_ret_twice = 1;
          }
        }
        lb_printf(&buf, ")%s\n", is_ret_twice ? " #1" : "");
        if (need_cast) {
          if (c->ret_f64)
            lb_printf(&buf, "  %%v%u = bitcast double %%cr%u to i64\n", i, i);
          else
            lb_printf(&buf, "  %%v%u = bitcast i64 %%cr%u to double\n", i, i);
        }
        break;
      }
      default:
        err = air_opcode_name(v->op);
        break;
      }
    }
    if (err || buf.oom) break;

    /* Block terminator */
    switch (blk->exit) {
    case AIR_RET: {
      if (f->ret_f64) {
        unsigned tr = ++tmp_seq;
        lb_coerce_to_f64(&buf, tr, blk->result, f->v[blk->result].type);
        lb_printf(&buf, "  ret double %%cf%u\n", tr);
      } else {
        unsigned tr = ++tmp_seq;
        lb_coerce_to_i64(&buf, tr, blk->result, f->v[blk->result].type);
        lb_printf(&buf, "  ret i64 %%ci%u\n", tr);
      }
      break;
    }
    case AIR_JMP:
      lb_printf(&buf, "  br label %%b%u\n", blk->target);
      break;
    case AIR_NEXT:
      if (k + 1 >= f->nb) { err = "fallthrough past last block"; break; }
      lb_printf(&buf, "  br label %%b%u\n", k + 1);
      break;
    case AIR_JNZ: {
      unsigned tc = ++tmp_seq;
      lb_coerce_to_i64(&buf, tc, blk->result, f->v[blk->result].type);
      lb_printf(&buf, "  %%jc%u = icmp ne i64 %%ci%u, 0\n"
                      "  br i1 %%jc%u, label %%b%u, label %%b%u\n",
                k, tc, k, blk->target, k + 1);
      break;
    }
    case AIR_SWITCH: {
      if (blk->target >= f->nswitches) { err = "switch index out of range"; break; }
      const AirSwitch *sw = &f->switches[blk->target];
      unsigned tc = ++tmp_seq;
      lb_coerce_to_i64(&buf, tc, blk->result, f->v[blk->result].type);
      lb_printf(&buf, "  switch i64 %%ci%u, label %%b%u [\n", tc, sw->default_block);
      for (unsigned j = 0; j < sw->count; ++j) {
        const AirSwitchCase *sc = &f->switch_cases[sw->start + j];
        if (sc->span > 256) { err = "large switch case span"; break; }
        for (uint64_t d = 0; d <= sc->span; ++d) {
          lb_printf(&buf, "    i64 %llu, label %%b%u\n",
                    (unsigned long long)(sc->key + d), sc->block);
        }
      }
      lb_printf(&buf, "  ]\n");
      break;
    }
    case AIR_TRAP:
      lb_printf(&buf, "  call void @llvm.trap()\n  unreachable\n");
      break;
    default:
      err = "unsupported terminator";
      break;
    }
  }

  lb_printf(&buf, "}\n\n");
  if (buf.oom) err = "out of memory";
  if (!err) {
    *out_str = buf.data;
    *out_len = buf.len;
    return NULL;
  }
  free(buf.data);
  return err;
}

const char *air_emit_llvm_fn(FILE *out, const AirFunction *f,
                             const AirLlvmOptions *opts,
                             const AirLlvmCallbacks *cb) {
  if (!out) return "invalid arguments";
  char *str = NULL;
  size_t len = 0;
  const char *err = air_emit_llvm_fn_str(&str, &len, f, opts, cb);
  if (err) return err;
  if (fwrite(str, 1, len, out) != len) err = "write failed";
  free(str);
  return err;
}

const char *air_llvm_intrinsics_str(void) {
  return "declare double @llvm.fabs.f64(double)\n"
         "declare float @llvm.fabs.f32(float)\n"
         "declare double @llvm.sqrt.f64(double)\n"
         "declare float @llvm.sqrt.f32(float)\n"
         "declare double @llvm.fma.f64(double, double, double)\n"
         "declare float @llvm.fma.f32(float, float, float)\n"
         "declare i64 @llvm.fptosi.sat.i64.f64(double)\n"
         "declare i64 @llvm.fptoui.sat.i64.f64(double)\n"
         "declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1)\n"
         "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n"
         "declare void @llvm.memset.inline.p0.i64(ptr, i8, i64, i1)\n"
         "declare i64 @llvm.cttz.i64(i64, i1)\n"
         "declare i32 @llvm.cttz.i32(i32, i1)\n"
         "declare i16 @llvm.cttz.i16(i16, i1)\n"
         "declare i64 @llvm.ctlz.i64(i64, i1)\n"
         "declare i32 @llvm.ctlz.i32(i32, i1)\n"
         "declare void @llvm.trap()\n"
         "attributes #1 = { returns_twice }\n\n";
}

void air_emit_llvm_intrinsics(FILE *out) {
  if (!out) return;
  fputs(air_llvm_intrinsics_str(), out);
}
