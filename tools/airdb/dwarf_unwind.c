/* DWARF CFI (.eh_frame) unwinder for airdb. See dwarf_unwind.h for scope.
 *
 * Layout references: DWARF5 section 6.4 (call frame information), LSB
 * "Exception Frames" for the .eh_frame pointer encodings and augmentation
 * string. All reads are bounded; unsupported expressions fail the step so
 * callers can fall back to the %rbp chain instead of printing a wrong frame. */
#include "dwarf_unwind.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CFI_MAX_REG = 17, CFI_SAVED_STATES = 8 };

typedef enum {
  CFI_UNDEFINED = 0,
  CFI_SAME_VALUE,
  CFI_OFFSET,    /* value saved at CFA + offset */
  CFI_VAL_OFFSET,/* value is CFA + offset */
  CFI_REGISTER,  /* value lives in another register */
  CFI_EXPR_ADDR, /* expression yields the address of the saved value */
  CFI_VAL_EXPR,  /* expression yields the value itself */
  CFI_UNSUPPORTED
} CfiRuleKind;

typedef struct {
  uint8_t kind;
  int32_t reg;
  int64_t offset;
  const uint8_t *expr;
  uint32_t expr_len;
} CfiRule;

typedef struct {
  CfiRule rules[CFI_MAX_REG];
  int cfa_reg;
  int64_t cfa_offset;
  const uint8_t *cfa_expr;
  uint32_t cfa_expr_len;
  int cfa_valid;
  int return_reg;
} CfiState;

typedef struct {
  uint64_t code_align;
  int64_t data_align;
  unsigned return_reg;
  uint8_t fde_encoding;
  uint8_t has_z; /* CIE augmentation starts with 'z': FDEs carry aug data */
  const uint8_t *insns;
  const uint8_t *insns_end;
} Cie;

struct AirdbCfi {
  const uint8_t *start;
  const uint8_t *end;
  uint64_t addr;
  uint64_t load_bias;
  char error[96]; /* last failure reason, exposed by airdb_cfi_error */
};

static void set_error(AirdbCfi *cfi, const char *what, uint64_t detail) {
  if (!cfi || cfi->error[0]) return;
  if (detail)
    snprintf(cfi->error, sizeof cfi->error, "%s (opcode 0x%llx)", what,
             (unsigned long long)detail);
  else
    snprintf(cfi->error, sizeof cfi->error, "%s", what);
}

static uint64_t rd64le(const uint8_t *p) {
  uint64_t v = 0;
  for (unsigned i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (i * 8);
  return v;
}
static uint32_t rd32le(const uint8_t *p) {
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= (uint32_t)p[i] << (i * 8);
  return v;
}

static int read_uleb(const uint8_t **pp, const uint8_t *end, uint64_t *out) {
  const uint8_t *p = *pp;
  uint64_t v = 0;
  unsigned shift = 0;
  while (p < end) {
    uint8_t b = *p++;
    if (shift < 64) v |= (uint64_t)(b & 0x7fu) << shift;
    if (!(b & 0x80u)) { *pp = p; *out = v; return 1; }
    shift += 7;
    if (shift >= 70) return 0;
  }
  return 0;
}

static int read_sleb(const uint8_t **pp, const uint8_t *end, int64_t *out) {
  const uint8_t *p = *pp;
  uint64_t v = 0;
  unsigned shift = 0;
  uint8_t b = 0;
  while (p < end) {
    b = *p++;
    if (shift < 64) v |= (uint64_t)(b & 0x7fu) << shift;
    shift += 7;
    if (!(b & 0x80u)) {
      if (shift < 64 && (b & 0x40u)) v |= ~UINT64_C(0) << shift;
      *pp = p;
      *out = (int64_t)v;
      return 1;
    }
    if (shift >= 70) return 0;
  }
  return 0;
}

/* Encoded pointer per LSB 7.2.1. Only encodings used by .eh_frame on the
 * supported targets are accepted; alignment/indirect/textrel/datarel fail. */
static int read_encoded(const AirdbCfi *cfi, const uint8_t **pp, const uint8_t *end,
                        uint8_t encoding, uint64_t *out) {
  if (encoding == 0xffu) { *out = 0; return 1; }
  const uint8_t *p = *pp;
  uint64_t base = 0;
  switch (encoding & 0x70u) {
    case 0x00: base = 0; break;
    case 0x10: base = cfi->addr + (uint64_t)(p - cfi->start) + cfi->load_bias; break;
    default: return 0; /* textrel/datarel/funcrel/aligned not needed here */
  }
  uint64_t value = 0;
  switch (encoding & 0x0fu) {
    case 0x00: /* absptr */
      if (end - p < 8) return 0;
      value = rd64le(p);
      p += 8;
      break;
    case 0x01: if (!read_uleb(&p, end, &value)) return 0; break;
    case 0x02:
      if (end - p < 2) return 0;
      value = (uint64_t)p[0] | (uint64_t)p[1] << 8; p += 2; break;
    case 0x03:
      if (end - p < 4) return 0;
      value = rd32le(p); p += 4; break;
    case 0x04:
      if (end - p < 8) return 0;
      value = rd64le(p); p += 8; break;
    case 0x09: { int64_t s; if (!read_sleb(&p, end, &s)) return 0; value = (uint64_t)s; break; }
    case 0x0a: case 0x0b: case 0x0c: {
      unsigned n = (encoding & 0x0fu) == 0x0a ? 2u
                 : (encoding & 0x0fu) == 0x0b ? 4u : 8u;
      if ((size_t)(end - p) < n) return 0;
      int64_t s = 0;
      for (unsigned i = 0; i < n; ++i) s |= (int64_t)p[i] << (i * 8);
      unsigned bits = n * 8;
      if (bits < 64 && (s & (INT64_C(1) << (bits - 1)))) s -= INT64_C(1) << bits;
      value = (uint64_t)s; p += n; break;
    }
    default: return 0;
  }
  *pp = p;
  *out = base + value;
  return 1;
}

static uint64_t reg_get(const AirdbRegisters *r, unsigned dwarf_reg) {
  size_t count = 0;
  const AirdbRegDesc *descs = airdb_arch_reg_descs(AIRDB_ARCH_X86_64, &count);
  for (size_t i = 0; i < count; ++i)
    if (descs[i].dwarf_num == (int16_t)dwarf_reg)
      return airdb_read_reg_desc(r, &descs[i]);
  return 0;
}

static void reg_put(AirdbRegisters *r, unsigned dwarf_reg, uint64_t value) {
  size_t count = 0;
  const AirdbRegDesc *descs = airdb_arch_reg_descs(AIRDB_ARCH_X86_64, &count);
  for (size_t i = 0; i < count; ++i) {
    if (descs[i].dwarf_num == (int16_t)dwarf_reg && descs[i].size == 8) {
      memcpy((uint8_t *)r + descs[i].offset, &value, 8);
      return;
    }
  }
}

static void rule_reset(CfiState *st) {
  for (unsigned i = 0; i < CFI_MAX_REG; ++i)
    st->rules[i] = (CfiRule){.kind = CFI_UNDEFINED};
  st->cfa_reg = -1;
  st->cfa_offset = 0;
  st->cfa_valid = 0;
}

static void rule_set(CfiState *st, unsigned reg, CfiRuleKind kind, int32_t src, int64_t offset) {
  if (reg >= CFI_MAX_REG) return;
  st->rules[reg] = (CfiRule){.kind = (uint8_t)kind, .reg = src, .offset = offset};
}

/* Evaluate the pure-register/arithmetic subset of DWARF expressions used by
 * CFI. Memory (DW_OP_deref) is not available here, so such expressions fail
 * and the caller reports an explicit diagnostic instead of a wrong frame. */
static int eval_expr(const uint8_t *expr, size_t len, const AirdbRegisters *regs,
                     uint64_t *out) {
  uint64_t stack[16];
  unsigned sp = 0;
  size_t i = 0;
  while (i < len) {
    uint8_t op = expr[i++];
    if (op >= 0x50u && op <= 0x6fu) { /* DW_OP_regN */
      if (sp >= 16) return 0;
      stack[sp++] = reg_get(regs, op - 0x50u);
      continue;
    }
    if (op >= 0x70u && op <= 0x8fu) { /* DW_OP_bregN */
      int64_t off;
      const uint8_t *next = expr + i;
      if (!read_sleb(&next, expr + len, &off) || sp >= 16) return 0;
      i = (size_t)(next - expr);
      stack[sp++] = reg_get(regs, op - 0x70u) + (uint64_t)off;
      continue;
    }
    switch (op) {
    case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x0c: case 0x0d: case 0x0e: case 0x0f: { /* DW_OP_const{1,2,4,8}{u,s} */
      unsigned n = 1u << ((op - 0x08u) / 2u);
      int is_signed = (op & 1u) != 0;
      if (len - i < n || sp >= 16) return 0;
      uint64_t v = 0;
      for (unsigned k = 0; k < n; ++k) v |= (uint64_t)expr[i + k] << (k * 8);
      if (is_signed && n < 8) {
        unsigned bits = n * 8;
        if (v & (UINT64_C(1) << (bits - 1))) v |= ~UINT64_C(0) << bits;
      }
      stack[sp++] = v;
      i += n;
      break;
    }
    case 0x10: { /* DW_OP_constu */
      uint64_t v;
      const uint8_t *next = expr + i;
      if (!read_uleb(&next, expr + len, &v) || sp >= 16) return 0;
      i = (size_t)(next - expr);
      stack[sp++] = v;
      break;
    }
    case 0x11: { /* DW_OP_consts */
      int64_t v;
      const uint8_t *next = expr + i;
      if (!read_sleb(&next, expr + len, &v) || sp >= 16) return 0;
      i = (size_t)(next - expr);
      stack[sp++] = (uint64_t)v;
      break;
    }
    case 0x22: /* DW_OP_plus */
      if (sp < 2) return 0;
      stack[sp - 2] += stack[sp - 1];
      --sp;
      break;
    case 0x23: { /* DW_OP_plus_uconst */
      uint64_t v;
      const uint8_t *next = expr + i;
      if (!sp || !read_uleb(&next, expr + len, &v)) return 0;
      i = (size_t)(next - expr);
      stack[sp - 1] += v;
      break;
    }
    case 0x12: /* DW_OP_dup */
      if (!sp || sp >= 16) return 0;
      stack[sp] = stack[sp - 1];
      ++sp;
      break;
    case 0x13: /* DW_OP_drop */
      if (!sp) return 0;
      --sp;
      break;
    default: /* incl. DW_OP_deref: needs inferior memory */
      return 0;
    }
  }
  if (sp != 1) return 0;
  *out = stack[0];
  return 1;
}

/* Execute a CFI instruction stream until the current location passes target. */
static int run_cfi(const AirdbCfi *cfi, const Cie *cie, CfiState *st,
                   const CfiState *initial, const uint8_t *p, const uint8_t *end,
                   uint64_t *loc, uint64_t target) {
  (void)cfi;
  CfiState saved[CFI_SAVED_STATES];
  unsigned nsaved = 0;
  while (p < end) {
    if (*loc > target) return 1;
    uint8_t op = *p++;
    uint8_t high = op & 0xc0u;
    uint64_t u = 0;
    int64_t s = 0;
    if (high == 0x40u) { /* advance_loc */
      *loc += (uint64_t)(op & 0x3fu) * cie->code_align;
    } else if (high == 0x80u) { /* offset */
      if (!read_uleb(&p, end, &u)) return 0;
      rule_set(st, op & 0x3fu, CFI_OFFSET, -1, (int64_t)u * cie->data_align);
    } else if (high == 0xc0u) { /* restore */
      unsigned reg = op & 0x3fu;
      if (reg < CFI_MAX_REG) st->rules[reg] = initial->rules[reg];
    } else {
      switch (op) {
      case 0x00: break; /* nop */
      case 0x01: { /* set_loc */
        uint64_t addr = 0;
        if (!read_encoded(cfi, &p, end, cie->fde_encoding, &addr)) return 0;
        *loc = addr;
        break;
      }
      case 0x02: if (p >= end) return 0; *loc += (uint64_t)*p++ * cie->code_align; break;
      case 0x03: if (end - p < 2) return 0; *loc += ((uint64_t)p[0] | (uint64_t)p[1] << 8) * cie->code_align; p += 2; break;
      case 0x04: if (end - p < 4) return 0; *loc += (uint64_t)rd32le(p) * cie->code_align; p += 4; break;
      case 0x05: { /* offset_extended */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg) || !read_uleb(&p, end, &u)) return 0;
        rule_set(st, (unsigned)reg, CFI_OFFSET, -1, (int64_t)u * cie->data_align);
        break;
      }
      case 0x06: { /* restore_extended */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg)) return 0;
        if (reg < CFI_MAX_REG) st->rules[reg] = initial->rules[reg];
        break;
      }
      case 0x07: { uint64_t reg; if (!read_uleb(&p, end, &reg)) return 0; rule_set(st, (unsigned)reg, CFI_UNDEFINED, -1, 0); break; }
      case 0x08: { uint64_t reg; if (!read_uleb(&p, end, &reg)) return 0; rule_set(st, (unsigned)reg, CFI_SAME_VALUE, -1, 0); break; }
      case 0x09: { /* register */
        uint64_t r1, r2;
        if (!read_uleb(&p, end, &r1) || !read_uleb(&p, end, &r2)) return 0;
        rule_set(st, (unsigned)r1, CFI_REGISTER, (int32_t)r2, 0);
        break;
      }
      case 0x0a: /* remember_state */
        if (nsaved >= CFI_SAVED_STATES) return 0;
        saved[nsaved++] = *st;
        break;
      case 0x0b: /* restore_state */
        if (!nsaved) return 0;
        *st = saved[--nsaved];
        break;
      case 0x0c: { /* def_cfa */
        uint64_t reg, off;
        if (!read_uleb(&p, end, &reg) || !read_uleb(&p, end, &off)) return 0;
        st->cfa_reg = (int)reg; st->cfa_offset = (int64_t)off; st->cfa_valid = 1;
        st->cfa_expr = NULL;
        break;
      }
      case 0x0d: { uint64_t reg; if (!read_uleb(&p, end, &reg)) return 0; st->cfa_reg = (int)reg; st->cfa_expr = NULL; break; }
      case 0x0e: { uint64_t off; if (!read_uleb(&p, end, &off)) return 0; st->cfa_offset = (int64_t)off; st->cfa_expr = NULL; break; }
      case 0x0f: { /* def_cfa_expression */
        uint64_t len;
        if (!read_uleb(&p, end, &len) || (uint64_t)(end - p) < len) return 0;
        st->cfa_expr = p;
        st->cfa_expr_len = (uint32_t)len;
        st->cfa_valid = 1;
        p += len;
        break;
      }
      case 0x10: { /* expression: address of the saved register */
        uint64_t reg, len;
        if (!read_uleb(&p, end, &reg) || !read_uleb(&p, end, &len) || (uint64_t)(end - p) < len) return 0;
        rule_set(st, (unsigned)reg, CFI_EXPR_ADDR, -1, 0);
        if (reg < CFI_MAX_REG) {
          st->rules[reg].expr = p;
          st->rules[reg].expr_len = (uint32_t)len;
        }
        p += len;
        break;
      }
      case 0x11: { /* offset_extended_sf */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg) || !read_sleb(&p, end, &s)) return 0;
        rule_set(st, (unsigned)reg, CFI_OFFSET, -1, s * cie->data_align);
        break;
      }
      case 0x12: { /* def_cfa_sf */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg) || !read_sleb(&p, end, &s)) return 0;
        st->cfa_reg = (int)reg; st->cfa_offset = s * cie->data_align; st->cfa_valid = 1;
        st->cfa_expr = NULL;
        break;
      }
      case 0x13: { /* def_cfa_offset_sf */
        if (!read_sleb(&p, end, &s)) return 0;
        st->cfa_offset = s * cie->data_align;
        break;
      }
      case 0x14: { /* val_offset */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg) || !read_uleb(&p, end, &u)) return 0;
        rule_set(st, (unsigned)reg, CFI_VAL_OFFSET, -1, (int64_t)u * cie->data_align);
        break;
      }
      case 0x15: { /* val_offset_sf */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg) || !read_sleb(&p, end, &s)) return 0;
        rule_set(st, (unsigned)reg, CFI_VAL_OFFSET, -1, s * cie->data_align);
        break;
      }
      case 0x16: { /* val_expression: value of the register */
        uint64_t reg, len;
        if (!read_uleb(&p, end, &reg) || !read_uleb(&p, end, &len) || (uint64_t)(end - p) < len) return 0;
        rule_set(st, (unsigned)reg, CFI_VAL_EXPR, -1, 0);
        if (reg < CFI_MAX_REG) {
          st->rules[reg].expr = p;
          st->rules[reg].expr_len = (uint32_t)len;
        }
        p += len;
        break;
      }
      case 0x2d: { /* GNU window save */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg)) return 0;
        rule_set(st, (unsigned)reg, CFI_UNSUPPORTED, -1, 0);
        break;
      }
      case 0x2e: case 0x2f: { /* GNU args_size / negative offset ext */
        if (!read_uleb(&p, end, &u)) return 0;
        break;
      }
      case 0x30: { /* GNU negative offset extended */
        uint64_t reg;
        if (!read_uleb(&p, end, &reg) || !read_uleb(&p, end, &u)) return 0;
        rule_set(st, (unsigned)reg, CFI_OFFSET, -1, -(int64_t)u * cie->data_align);
        break;
      }
      default:
        return 0; /* unknown opcode: refuse to guess */
      }
    }
  }
  return 1;
}

static int parse_cie(const AirdbCfi *cfi, const uint8_t *record, const uint8_t *record_end,
                     const uint8_t *id_field, Cie *cie) {
  const uint8_t *p = id_field + 4;
  if (p >= record_end) return 0;
  uint8_t version = *p++;
  const uint8_t *aug_end = (const uint8_t *)memchr(p, 0, (size_t)(record_end - p));
  if (!aug_end) return 0;
  const char *aug = (const char *)p;
  p = aug_end + 1;
  uint8_t addr_size = 8;
  if (version >= 4) {
    if (record_end - p < 2) return 0;
    addr_size = *p++;
    ++p; /* segment size */
    if (addr_size != 8) return 0;
  }
  if (!read_uleb(&p, record_end, &cie->code_align)) return 0;
  if (!read_sleb(&p, record_end, &cie->data_align)) return 0;
  uint64_t ret = 0;
  if (version == 1) {
    if (p >= record_end) return 0;
    ret = *p++;
  } else if (!read_uleb(&p, record_end, &ret)) {
    return 0;
  }
  cie->return_reg = (unsigned)ret;
  cie->fde_encoding = 0;
  int has_z = aug[0] == 'z';
  cie->has_z = (uint8_t)has_z;
  if (has_z) {
    uint64_t aug_len = 0;
    if (!read_uleb(&p, record_end, &aug_len) || (uint64_t)(record_end - p) < aug_len) return 0;
    const uint8_t *ap = p, *aend = p + aug_len;
    for (const char *c = aug + 1; *c; ++c) {
      if (*c == 'R') {
        if (ap >= aend) return 0;
        cie->fde_encoding = *ap++;
      } else if (*c == 'L') {
        if (ap >= aend) return 0;
        ++ap;
      } else if (*c == 'P') {
        if (ap >= aend) return 0;
        uint8_t enc = *ap++;
        uint64_t ignored = 0;
        if (!read_encoded(cfi, &ap, aend, enc, &ignored)) return 0;
      } else if (*c == 'S') {
        /* signal frame */
      } else if (*c == 'B' || *c == 'G') {
        /* aarch64/riscv augmentation without data */
      } else {
        break;
      }
    }
    p += aug_len;
  }
  cie->insns = p;
  cie->insns_end = record_end;
  (void)record;
  return 1;
}

static int find_fde(const AirdbCfi *cfi, uint64_t pc, Cie *cie_out,
                    uint64_t *loc_out, const uint8_t **insns_out, const uint8_t **insns_end_out) {
  const uint8_t *p = cfi->start;
  while (p + 4 <= cfi->end) {
    uint32_t len = rd32le(p);
    p += 4;
    if (len == 0) break;
    if (len == 0xffffffffu) {
      if (cfi->end - p < 8) return 0;
      uint64_t len64 = rd64le(p);
      p += 8;
      if (len64 > (uint64_t)(cfi->end - p)) return 0;
      if (len64 == 0) break;
      len = (uint32_t)len64; /* not expected on 64-bit ELF, bounded below */
    }
    if ((uint64_t)(cfi->end - p) < len) return 0;
    const uint8_t *record_end = p + len;
    if (record_end - p < 4) return 0;
    const uint8_t *id_field = p;
    uint32_t id = rd32le(p);
    p += 4;
    if (id == 0) { p = record_end; continue; } /* CIE */
    const uint8_t *cie_start = id_field - id;
    if (cie_start < cfi->start || cie_start >= id_field) return 0;
    Cie cie = {0};
    /* The CIE's instruction stream ends at the CIE record, not at this FDE. */
    if ((uint64_t)(cfi->end - cie_start) < 4) return 0;
    const uint8_t *cie_end = cie_start + 4 + rd32le(cie_start);
    if (cie_end > cfi->end || !parse_cie(cfi, cie_start, cie_end, cie_start + 4, &cie)) {
      p = record_end;
      continue;
    }
    const uint8_t *q = p;
    uint64_t initial = 0, range = 0;
    if (!read_encoded(cfi, &q, record_end, cie.fde_encoding, &initial)) { p = record_end; continue; }
    if (!read_encoded(cfi, &q, record_end, (uint8_t)(cie.fde_encoding & 0x0fu), &range)) { p = record_end; continue; }
    if (cie.has_z && q < record_end) {
      /* 'z' augmentation data (LSDA etc.); present even without an 'R'
       * pointer encoding. */
      uint64_t aug_len = 0;
      if (!read_uleb(&q, record_end, &aug_len) || (uint64_t)(record_end - q) < aug_len) { p = record_end; continue; }
      q += aug_len;
    }
    if (pc >= initial && pc - initial < range) {
      *cie_out = cie;
      *loc_out = initial;
      *insns_out = q;
      *insns_end_out = record_end;
      return 1;
    }
    p = record_end;
  }
  return 0;
}

AirdbCfi *airdb_cfi_open(const uint8_t *eh_frame, size_t size,
                         uint64_t eh_frame_addr, uint64_t load_bias) {
  if (!eh_frame || size < 8) return NULL;
  AirdbCfi *cfi = calloc(1, sizeof *cfi);
  if (!cfi) return NULL;
  cfi->start = eh_frame;
  cfi->end = eh_frame + size;
  cfi->addr = eh_frame_addr;
  cfi->load_bias = load_bias;
  return cfi;
}

void airdb_cfi_close(AirdbCfi *cfi) { free(cfi); }

/* Build the rule state for pc. Returns 1 with the CFA state filled. */
static int frame_state(AirdbCfi *cfi, uint64_t pc, CfiState *out) {
  Cie cie = {0};
  uint64_t loc = 0;
  const uint8_t *insns = NULL, *insns_end = NULL;
  if (!find_fde(cfi, pc, &cie, &loc, &insns, &insns_end)) return 0;
  CfiState initial;
  rule_reset(&initial);
  uint64_t current = loc;
  if (!run_cfi(cfi, &cie, &initial, &initial, cie.insns, cie.insns_end, &current, UINT64_MAX))
    return 0;
  initial.return_reg = (int)cie.return_reg;
  CfiState state = initial;
  current = loc;
  if (!run_cfi(cfi, &cie, &state, &initial, insns, insns_end, &current, pc))
    return 0;
  if (!state.cfa_valid || state.cfa_reg < 0) return 0;
  *out = state;
  return 1;
}

const char *airdb_cfi_error(const AirdbCfi *cfi) {
  return cfi && cfi->error[0] ? cfi->error : NULL;
}

static int state_cfa(AirdbCfi *cfi, const CfiState *st, const AirdbRegisters *regs,
                     uint64_t *out) {
  if (st->cfa_expr) {
    if (!eval_expr(st->cfa_expr, st->cfa_expr_len, regs, out)) {
      set_error(cfi, "unsupported DW_CFA_def_cfa_expression", 0);
      return 0;
    }
  } else {
    *out = reg_get(regs, (unsigned)st->cfa_reg) + (uint64_t)st->cfa_offset;
  }
  return *out != 0;
}

int airdb_cfi_cfa(AirdbCfi *cfi, uint64_t pc, const AirdbRegisters *regs,
                  uint64_t *cfa_out) {
  if (!cfi || !regs || !cfa_out) return 0;
  cfi->error[0] = '\0';
  CfiState st;
  if (!frame_state(cfi, pc, &st)) {
    set_error(cfi, "no CFI entry for PC", pc);
    return 0;
  }
  return state_cfa(cfi, &st, regs, cfa_out);
}

int airdb_cfi_unwind(AirdbCfi *cfi, uint64_t pc, const AirdbRegisters *regs,
                     AirdbCfiRead read, void *read_ctx,
                     uint64_t *cfa_out, AirdbRegisters *caller) {
  if (!cfi || !regs || !read || !cfa_out || !caller) return 0;
  cfi->error[0] = '\0';
  CfiState st;
  if (!frame_state(cfi, pc, &st)) {
    set_error(cfi, "no CFI entry for PC", pc);
    return 0;
  }
  if (st.return_reg < 0 || st.return_reg >= CFI_MAX_REG) {
    set_error(cfi, "invalid return-address column", (uint64_t)st.return_reg);
    return 0;
  }
  uint64_t cfa = 0;
  if (!state_cfa(cfi, &st, regs, &cfa)) return 0;

  AirdbRegisters next = *regs;
  int have_ra = 0;
  uint64_t ra = 0;
  for (unsigned reg = 0; reg < CFI_MAX_REG; ++reg) {
    const CfiRule *rule = &st.rules[reg];
    uint64_t value = 0;
    switch (rule->kind) {
    case CFI_UNDEFINED: continue;
    case CFI_UNSUPPORTED:
      set_error(cfi, "unsupported CFI rule", reg);
      return 0;
    case CFI_SAME_VALUE: continue;
    case CFI_REGISTER: value = reg_get(regs, (unsigned)rule->reg); break;
    case CFI_VAL_OFFSET: value = cfa + (uint64_t)rule->offset; break;
    case CFI_OFFSET:
      if (!read(read_ctx, cfa + (uint64_t)rule->offset, &value, sizeof value)) return 0;
      break;
    case CFI_EXPR_ADDR: {
      uint64_t addr = 0;
      if (!eval_expr(rule->expr, rule->expr_len, regs, &addr)) {
        set_error(cfi, "unsupported DW_CFA_expression", reg);
        return 0;
      }
      if (!read(read_ctx, addr, &value, sizeof value)) return 0;
      break;
    }
    case CFI_VAL_EXPR:
      if (!eval_expr(rule->expr, rule->expr_len, regs, &value)) {
        set_error(cfi, "unsupported DW_CFA_val_expression", reg);
        return 0;
      }
      break;
    default: return 0;
    }
    if ((int)reg == st.return_reg) { ra = value; have_ra = 1; }
    else reg_put(&next, reg, value);
  }
  if (!have_ra) {
    /* Convention for leaf frames: the return address sits at CFA-8. */
    if (!read(read_ctx, cfa - 8, &ra, sizeof ra)) return 0;
  }
  if (!ra) return 0;
  next.rip = ra;
  next.rsp = cfa;
  if (ra == regs->rip && next.rsp == regs->rsp) return 0;
  *cfa_out = cfa;
  *caller = next;
  return 1;
}
