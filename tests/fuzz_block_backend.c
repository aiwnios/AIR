/* libFuzzer + ASan/UBSan harness for the Aiwnios typed block IR, optimizer,
 * x86-64 ABI/regalloc/layout pass, byte encoder, and rel32 fixups.
 * Builds standalone against air/x64_layout.h (no MIR dependency). */
#include "air/x64_layout.h"

static uint8_t rd_u8(const uint8_t **p, const uint8_t *end) {
  if (*p >= end) return 0;
  return *(*p)++;
}
static uint32_t rd_u32(const uint8_t **p, const uint8_t *end) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) v |= (uint32_t)rd_u8(p, end) << (8 * i);
  return v;
}
static uint64_t rd_u64(const uint8_t **p, const uint8_t *end) {
  uint64_t lo = rd_u32(p, end), hi = rd_u32(p, end);
  return lo | (hi << 32);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 8) return 0;
  const uint8_t *p = data, *end = data + size;

  AirFunction f;
  memset(&f, 0, sizeof f);

  uint8_t flags = rd_u8(&p, end);
  f.argc = rd_u8(&p, end) % 12u;
  f.ret_f64 = (flags & 1) != 0;
  f.is_vararg = (flags & 2) != 0;
  f.is_aot = (flags & 4) != 0;
  f.use_avx = (flags & 8) != 0;
  f.frame_size = (int)(rd_u8(&p, end) * 8u);
  f.neg_span = (int)(rd_u8(&p, end) * 8u);
  f.extra_frame = (int)(rd_u8(&p, end) * 8u);
  if (flags & 16) {
    f.bc_base = 0x10000000ULL;
    f.bc_span = 0x40000000ULL;
    f.bc_shadow = 0x20000000ULL;
    f.bc_fail_fn = 0x30000000ULL;
  }

  /* Pinned regs (0..3 unique valid GPRs excluding RSP=4, RBP=5) */
  unsigned npins = rd_u8(&p, end) % 4u;
  static const int valid_pins[14] = {0,1,2,3,6,7,8,9,10,11,12,13,14,15};
  uint16_t pmask = 0;
  for (unsigned i = 0; i < npins; i++) {
    int r = valid_pins[rd_u8(&p, end) % 14u];
    if (!(pmask & (1u << (unsigned)r))) {
      pmask |= (1u << (unsigned)r);
      f.pin_regs[f.npins++] = r;
    }
  }

  f.param_f64 = (uint8_t *)calloc(f.argc ? f.argc : 1, 1);
  for (unsigned i = 0; i < f.argc; i++)
    f.param_f64[i] = rd_u8(&p, end) & 1u;

  f.nvars = 1u + (rd_u8(&p, end) % 16u);
  f.vars = (AirVar *)calloc(f.nvars, sizeof *f.vars);
  for (unsigned i = 0; i < f.nvars; i++) {
    f.vars[i].type = (rd_u8(&p, end) & 3u) == 0 ? AIR_F64 : AIR_I64;
    f.vars[i].uses = 1u + (rd_u8(&p, end) % 8u);
  }

  f.nb = 1u + (rd_u8(&p, end) % 8u);
  f.block = (AirBlock *)calloc(f.nb, sizeof *f.block);
  f.vcap = 256;
  f.v = (AirValue *)calloc(f.vcap, sizeof *f.v);
  f.callcap = 16;
  f.calls = (AirCall *)calloc(f.callcap, sizeof *f.calls);
  f.call_argcap = 64;
  f.call_args = (AirCallArg *)calloc(f.call_argcap, sizeof *f.call_args);
  f.asmcap = 8;
  f.asms = (AirRawAsm *)calloc(f.asmcap, sizeof *f.asms);
  static const uint8_t nop_asm[2] = {0x90, 0x90};

  for (unsigned k = 0; k < f.nb; k++) {
    AirBlock *b = &f.block[k];
    b->start = f.nv;
    unsigned nins = 1u + (rd_u8(&p, end) % 24u);
    if (f.nv + nins > f.vcap) nins = f.vcap - f.nv;
    if (nins == 0) {
      f.nb = k;
      break;
    }
    for (unsigned j = 0; j < nins; j++) {
      unsigned id = f.nv++;
      AirValue *v = &f.v[id];
      unsigned avail = id - b->start;
      AirOp op = (AirOp)(rd_u8(&p, end) % (AIR_RAW_ASM + 1));
      int mem_aux=op==AIR_MEMORY?air_memory_aux((AirMemoryKind)(1+rd_u8(&p,end)%3),rd_u8(&p,end)):0;
      /* Ensure operand availability for chosen op */
      if (avail == 0 && (air_mode_arity(op, mem_aux) > 0 || op == AIR_CALL))
        op = AIR_IMM;
      if (op == AIR_ARG && f.argc == 0)
        op = AIR_IMM;
      if ((op == AIR_PIN_GET || op == AIR_PIN_SET || op == AIR_PIN_ADDR) && f.npins == 0)
        op = AIR_IMM;
      if (op == AIR_CALL && (f.ncalls >= f.callcap || f.ncall_args + 10 > f.call_argcap))
        op = AIR_IMM;
      if (op == AIR_RAW_ASM && f.nasms >= f.asmcap)
        op = AIR_IMM;

      v->op = op;
      v->line = (int)(j + 1);
      /* Assign valid result type for op */
      switch (op) {
      case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
      case AIR_FNEG: case AIR_FABS: case AIR_FSQRT:
      case AIR_I2F: case AIR_U2F: case AIR_BITCAST_I2F:
        v->type = AIR_F64;
        break;
      case AIR_ARG:
        v->imm = rd_u8(&p, end) % f.argc;
        v->type = f.param_f64[v->imm] ? AIR_F64 : AIR_I64;
        break;
      case AIR_VGET:
        v->imm = rd_u8(&p, end) % f.nvars;
        v->type = f.vars[v->imm].type;
        break;
      case AIR_VSET:
        v->imm = rd_u8(&p, end) % f.nvars;
        v->type = f.vars[v->imm].type;
        break;
      case AIR_IMM:
        v->type = (rd_u8(&p, end) & 3u) == 0 ? AIR_F64 : AIR_I64;
        v->imm = rd_u64(&p, end);
        break;
      case AIR_LOAD: {
        static const int ws[4] = {1, 2, 4, 8};
        int isf = (rd_u8(&p, end) & 3u) == 0;
        int w = isf ? 8 : ws[rd_u8(&p, end) & 3u];
        int sgn = rd_u8(&p, end) & 1u;
        v->aux = w | (sgn << 4) | (isf << 5);
        v->type = isf ? AIR_F64 : AIR_I64;
        break;
      }
      case AIR_STORE: {
        static const int ws[4] = {1, 2, 4, 8};
        int isf = (rd_u8(&p, end) & 3u) == 0;
        int w = isf ? 8 : ws[rd_u8(&p, end) & 3u];
        v->aux = w | (isf << 5);
        v->type = isf ? AIR_F64 : AIR_I64;
        break;
      }
      case AIR_SEXT: case AIR_ZEXT: {
        static const int ws[3] = {1, 2, 4};
        v->aux = ws[rd_u8(&p, end) % 3u];
        v->type = AIR_I64;
        break;
      }
      case AIR_ICMP:
        v->aux = (int)(rd_u8(&p, end) % 10u);
        v->type = AIR_I64;
        break;
      case AIR_FCMP:
        v->aux = (int)(rd_u8(&p, end) % 6u);
        v->type = AIR_I64;
        break;
      case AIR_PIN_GET: case AIR_PIN_SET:
        v->aux = f.pin_regs[rd_u8(&p, end) % (unsigned)f.npins];
        v->type = AIR_I64;
        break;
      case AIR_PIN_ADDR:
        v->aux = (int)(rd_u8(&p, end) % (unsigned)f.npins);
        v->type = AIR_I64;
        break;
      case AIR_LADDR:
        v->aux = (int)(rd_u8(&p, end) % f.nb);
        v->type = AIR_I64;
        break;
      case AIR_ATOMIC_RMW: {
        static const int ws[4] = {1, 2, 4, 8};
        int w = ws[rd_u8(&p, end) & 3u];
        int rmw = rd_u8(&p, end) % 5u;
        int sgn = rd_u8(&p, end) & 1u;
        v->aux = w | (rmw << 4) | (sgn << 8);
        v->type = AIR_I64;
        break;
      }
      case AIR_BITOP:
        v->aux = (int)(rd_u8(&p, end) & 7u);
        v->type = AIR_I64;
        break;
      case AIR_MEMORY:
        v->imm = 1u + (rd_u8(&p, end) % 64u);
        v->aux = mem_aux;
        v->type = AIR_I64;
        break;
      case AIR_BOUNDS_CHECK:
        v->aux = 1 + (rd_u8(&p, end) & 7);
        v->type = AIR_I64;
        break;
      case AIR_FRAME_ADDR:
        v->imm = (uint64_t)(int64_t)((int8_t)rd_u8(&p, end) * 8);
        v->type = AIR_I64;
        break;
      case AIR_CALL: {
        unsigned cid = f.ncalls++;
        AirCall *c = &f.calls[cid];
        c->arg_start = f.ncall_args;
        c->nargs = rd_u8(&p, end) % 10u;
        c->ret_f64 = rd_u8(&p, end) & 1u;
        c->is_vararg = rd_u8(&p, end) & 1u;
        c->is_short = rd_u8(&p, end) & 1u;
        c->has_vargc_val = c->is_vararg && (rd_u8(&p, end) & 1u);
        c->vargc_imm = rd_u8(&p, end);
        c->vargc_val = b->start + (rd_u8(&p, end) % avail);
        for (unsigned a = 0; a < c->nargs; a++) {
          unsigned av = b->start + (rd_u8(&p, end) % avail);
          f.call_args[f.ncall_args].val = av;
          f.call_args[f.ncall_args].is_f64 = air_is_f64_type(f.v[av].type);
          f.ncall_args++;
        }
        v->aux = (int)cid;
        v->a = b->start + (rd_u8(&p, end) % avail);
        v->type = c->ret_f64 ? AIR_F64 : AIR_I64;
        break;
      }
      case AIR_RAW_ASM: {
        unsigned aid = f.nasms++;
        f.asms[aid].bytes = nop_asm;
        f.asms[aid].len = sizeof nop_asm;
        v->aux = (int)aid;
        v->type = AIR_I64;
        break;
      }
      case AIR_SELECT:
        v->type = (rd_u8(&p, end) & 3u) == 0 ? AIR_F64 : AIR_I64;
        break;
      default:
        v->type = AIR_I64;
        break;
      }
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1) v->a = b->start + (rd_u8(&p, end) % avail);
      if (ar >= 2) v->b = b->start + (rd_u8(&p, end) % avail);
      if (ar == 3) v->c = b->start + (rd_u8(&p, end) % avail);
    }
    b->end = f.nv;
    unsigned bsz = b->end - b->start;
    AirExit ex = (AirExit)(rd_u8(&p, end) % 6u);
    if ((ex == AIR_NEXT || ex == AIR_JNZ) && k + 1 >= f.nb) ex = AIR_RET;
    b->exit = ex;
    b->result = b->start + (rd_u8(&p, end) % bsz);
    b->target = rd_u8(&p, end) % f.nb;
    b->line = (int)(k + 1);
  }

  if (f.nb > 0 && air_valid(&f)) {
    AirAllocation alloc;
    memset(&alloc, 0, sizeof alloc);
    X64Layout layout;
    memset(&layout, 0, sizeof layout);
    AirOffsets off;
    memset(&off, 0, sizeof off);
    X64Stream code;
    memset(&code, 0, sizeof code);

    if (air_optimize(&f, &alloc)) {
      if (x64_allocate(&f, &alloc, &layout)) {
        (void)x64_generate(&f, &alloc, &layout, &off, &code);
        /* Also fuzz x64_fixup & x64_patch_rel32 on arbitrary offsets */
        unsigned site = rd_u32(&p, end) % (code.len + 16u);
        unsigned tgt = rd_u32(&p, end) % (code.len + 16u);
        (void)x64_fixup(&code, site, tgt);
        (void)x64_patch_rel32(&code, site, (int32_t)rd_u32(&p, end));
      }
    }
    free(layout.arg_is_reg);
    free(layout.arg_loc);
    free(alloc.last);
    free(alloc.reg);
    free(alloc.spill);
    free(alloc.var_reg);
    free(alloc.var_slot);
    free(off.value);
    free(off.end);
    free(off.block);
    free(off.blob_refs);
    free(off.laddr_refs);
    free(code.bytes);
  }

  free(f.param_f64);
  free(f.vars);
  free(f.block);
  free(f.v);
  free(f.calls);
  free(f.call_args);
  free(f.asms);
  return 0;
}
