/* AIR 3: explicit, lossless value opcodes and backend metadata. */
const char *air_opcode_name(AirOp op) {
  static const char *const names[AIR_OP_COUNT] = {
#define AIR_OPCODE(symbol, name) [symbol] = #name,
#include "air/opcodes.def"
#undef AIR_OPCODE
  };
  return (unsigned)op < AIR_OP_COUNT ? names[op] : NULL;
}

const char *air_exit_name(AirExit exit) {
  static const char *const names[AIR_EXIT_COUNT] = {
#define AIR_EXITCODE(symbol, name) [symbol] = #name,
#include "air/exitcodes.def"
#undef AIR_EXITCODE
  };
  return (unsigned)exit < AIR_EXIT_COUNT ? names[exit] : NULL;
}

static int full_type_vb(const char *s, AirType *t, uint8_t *vb) {
  if (vb) *vb = 0;
  if (word(s,"f32")) { *t = AIR_F32; return 1; }
  if (word(s,"f64")) { *t = AIR_F64; return 1; }
  if (word(s,"svec")) { *t = AIR_SVEC; if (vb) *vb = 0; return 1; }
  if (word(s,"v128")) { *t = AIR_SVEC; if (vb) *vb = 16; return 1; }
  if (word(s,"v256")) { *t = AIR_SVEC; if (vb) *vb = 32; return 1; }
  if (word(s,"v512")) { *t = AIR_SVEC; if (vb) *vb = 64; return 1; }
  static const char *names[] = {"i8","u8","i16","u16","i32","u32"};
  for (unsigned j=0;j<sizeof names/sizeof names[0];j++)
    if (word(s,names[j])) { *t=(AirType)(AIR_I8+j); return 1; }
  return type(s,t);
}

static int full_type(const char *s, AirType *t) {
  return full_type_vb(s, t, NULL);
}

static int signed_aux(const char *s, int *out) {
  uint64_t bits;
  if (!literal(s,AIR_I64,&bits)) return 0;
  if (bits <= INT_MAX) *out = (int)bits;
  else if (bits >= UINT64_MAX - INT_MAX) *out = (int)(-1 - (int64_t)(UINT64_MAX - bits));
  else return 0;
  return 1;
}

static unsigned hex_digit(char c) {
  if (c >= '0' && c <= '9') return (unsigned)(c-'0');
  if (c >= 'a' && c <= 'f') return (unsigned)(c-'a'+10);
  if (c >= 'A' && c <= 'F') return (unsigned)(c-'A'+10);
  return 16;
}

static const char *full_meta(Program *p, int n, char **w) {
  AirFunction *f = &p->f;
  unsigned a[10] = {0};
  if (word(w[0],"frame") || word(w[0],"flags") || word(w[0],"pin")) {
    int is_frame = word(w[0],"frame"), is_pin = word(w[0],"pin");
    if (n != (is_frame ? 4 : is_pin ? 2 : 5)) return "wrong frame/flags/pin operand count";
    for (int i=1;i<n;i++)
      if (!number(w[i],is_frame ? (1U<<24) : is_pin ? 32 : 2,&a[i-1]))
        return "invalid frame/flags/pin field";
    if (is_frame) {
      f->frame_size = (int)a[0]; f->neg_span = (int)a[1]; f->extra_frame = (int)a[2];
    } else if (is_pin) {
      if (f->npins == 32) return "too many pinned registers";
      for (int i=0;i<f->npins;i++)
        if (f->pin_regs[i] == (int)a[0]) return "duplicate pin";
      f->pin_regs[f->npins++] = (int)a[0];
    } else {
      f->is_vararg = a[0]; f->is_aot = a[1]; f->use_avx = a[2]; f->use_cfg_analysis = a[3];
    }
  } else if (word(w[0],"feature")) {
    if (n != 2) return "expected feature avx2 or feature simd128";
    if (word(w[1],"avx2")) f->target_features |= AIR_FEATURE_AVX2;
    else if (word(w[1],"simd128")) f->target_features |= AIR_FEATURE_SIMD128;
#if AIR_EXPERIMENTAL_E2K_PACKED
    else if (word(w[1],"e2k-qp")) f->target_features |= AIR_FEATURE_E2K_QP;
#endif
    else return "unknown target feature";
  } else if (word(w[0],"bounds")) {
    if (n != 5 || !literal(w[1],AIR_U64,&f->bc_base) || !literal(w[2],AIR_U64,&f->bc_span) ||
        !literal(w[3],AIR_U64,&f->bc_shadow) || !literal(w[4],AIR_U64,&f->bc_fail_fn))
      return "expected bounds BASE SPAN SHADOW FAIL_FN";
  } else if (word(w[0],"switchcase") || word(w[0],"switchrange")) {
    int range = word(w[0],"switchrange");
    uint64_t key, last;
    if (n != 3 + range || !literal(w[1], *w[1] == '-' ? AIR_I64 : AIR_U64, &key) ||
        !number(w[2+range],FULL_MAX_BLOCKS,&a[0]) || f->nswitch_cases >= FULL_MAX_VALUES)
      return "expected switchcase KEY BLOCK or switchrange LOW HIGH BLOCK";
    last = key;
    if (range && (!literal(w[2], *w[2] == '-' ? AIR_I64 : AIR_U64, &last) ||
                  air_switch_order(last) < air_switch_order(key)))
      return "invalid signed switch range";
    if (!air_switch_reserve(f, f->nswitches, f->nswitch_cases + 1)) return "out of memory";
    f->switch_cases[f->nswitch_cases++] = (AirSwitchCase){key,a[0],last-key};
  } else if (word(w[0],"switchmap")) {
    if (n != 4 || !number(w[1],FULL_MAX_VALUES+1,&a[0]) ||
        !number(w[2],FULL_MAX_VALUES+1,&a[1]) || !number(w[3],FULL_MAX_BLOCKS,&a[2]) ||
        f->nswitches >= FULL_MAX_BLOCKS) return "expected switchmap FIRST COUNT DEFAULT";
    if (!air_switch_reserve(f, f->nswitches + 1, f->nswitch_cases)) return "out of memory";
    f->switches[f->nswitches++] = (AirSwitch){a[0],a[1],a[2]};
  } else if (word(w[0],"callarg")) {
    if (n != 3 || f->ncall_args == FULL_MAX_VALUES || !number(w[1],FULL_MAX_VALUES,&a[0]) ||
        !number(w[2],2,&a[1])) return "expected callarg VALUE IS_F64";
    if (!f->call_args) f->call_args = calloc(FULL_MAX_VALUES,sizeof *f->call_args);
    if (!f->call_args) return "out of memory";
    f->call_argcap = FULL_MAX_VALUES;
    f->call_args[f->ncall_args++] = (AirCallArg){.val=a[0],.is_f64=(uint8_t)a[1]};
  } else if (word(w[0],"call")) {
    int idx, imm;
    if (n != 11 || f->ncalls == FULL_MAX_VALUES) return "wrong call metadata field count or limit";
    for (int i=1;i<=7;i++)
      if (!number(w[i],i <= 2 ? FULL_MAX_VALUES+1 : 2,&a[i-1])) return "invalid call metadata";
    if (!signed_aux(w[8],&idx) || idx < -1 || !signed_aux(w[9],&imm) ||
        imm < 0 || imm > 255 || !number(w[10],FULL_MAX_VALUES,&a[7]))
      return "invalid call relocation or vararg metadata";
    if (!f->calls) f->calls = calloc(FULL_MAX_VALUES,sizeof *f->calls);
    if (!f->calls) return "out of memory";
    f->callcap = FULL_MAX_VALUES;
    f->calls[f->ncalls++] = (AirCall){
      .arg_start=a[0],.nargs=a[1],.ret_f64=a[2],.is_vararg=a[3],
      .is_short=a[4],.has_vargc_val=a[5],.frame_read_only=a[6],
      .short_data_idx=idx,.vargc_imm=imm,.vargc_val=a[7]};
  } else if (word(w[0],"raw")) {
    if (n != 4 || f->nasms == FULL_MAX_VALUES || !number(w[2],FULL_MAX_VALUES,&a[0]) ||
        !number(w[3],FULL_MAX_VALUES,&a[1])) return "expected raw HEX RELOC_START NRELOCS";
    size_t len = word(w[1],"-") ? 0 : strlen(w[1]);
    if (len & 1) return "raw needs pairs of hex digits";
    if (!f->asms) f->asms = calloc(FULL_MAX_VALUES,sizeof *f->asms);
    if (!f->asms) return "out of memory";
    f->asmcap = FULL_MAX_VALUES;
    uint8_t *bytes = malloc(len/2 + 1);
    if (!bytes) return "out of memory";
    for (size_t i=0;i<len;i+=2) {
      unsigned hi=hex_digit(w[1][i]), lo=hex_digit(w[1][i+1]);
      if (hi>15 || lo>15) { free(bytes); return "invalid hex in raw bytes"; }
      bytes[i/2] = (uint8_t)(hi*16+lo);
    }
    f->asms[f->nasms++] = (AirRawAsm){.bytes=bytes,.len=(unsigned)(len/2),.reloc_start=a[0],.nrelocs=a[1]};
  } else return "unknown AIR 3 declaration";
  return NULL;
}

/* Literal AirValue fields for producers which already have value IDs. */
static const char *full_value(Program *p, int n, char **w) {
  AirFunction *f=&p->f;
  unsigned id;
  AirValue v = {.line=(int)p->line};
  if (n != 9 || !number(w[0],FULL_MAX_VALUES,&id) || id != f->nv ||
      !word(w[1],"=") || !full_type_vb(w[3],&v.type,&v.vec_bytes) || !number(w[4],FULL_MAX_VALUES,&v.a) ||
      !number(w[5],FULL_MAX_VALUES,&v.b) || !number(w[6],FULL_MAX_VALUES,&v.c) ||
      !signed_aux(w[7],&v.aux) ||
      !literal(w[8],*w[8]=='-' ? AIR_I64 : AIR_U64,&v.imm))
    return "expected ID = OPCODE TYPE A B C AUX IMM";
  unsigned op=0;
  while (op < AIR_OP_COUNT && !word(w[2],air_opcode_name((AirOp)op))) op++;
  if (op == AIR_OP_COUNT) return "unknown opcode";
  v.op = (AirOp)op;
  if (!room_value(p)) return "too many values or out of memory";
  f->v[f->nv++] = v;
  return NULL;
}

static int text_memory_operand(const AirFunction *f, unsigned start, unsigned i, unsigned id) {
  if (!air_operand(start,i,id)) return 0;
  const AirValue *v=&f->v[id];
  AirOp op=v->op;
  return (unsigned)v->type < AIR_TYPE_COUNT && (unsigned)op < AIR_OP_COUNT &&
         op!=AIR_NOP && op!=AIR_VSET && op!=AIR_STORE;
}

const char *air_text_version_header(AirTextVersion version) {
  switch (version) {
  case AIR_TEXT_V3: return "air 3\n";
  case AIR_TEXT_V3_1: return "air 3.1\n";
  default: return NULL;
  }
}

size_t air_text_format_memory_record(char *out, size_t cap, AirTextVersion version,
                                     const AirFunction *f, unsigned block, unsigned id) {
  static const char *const types[AIR_TYPE_COUNT] = {
    [AIR_I64]="i64", [AIR_U64]="u64", [AIR_BOOL]="bool", [AIR_F64]="f64", [AIR_F32]="f32",
    [AIR_I8]="i8", [AIR_U8]="u8", [AIR_I16]="i16", [AIR_U16]="u16",
    [AIR_I32]="i32", [AIR_U32]="u32", [AIR_SVEC]="svec"
  };
  if (!air_text_version_header(version) || !f || !f->v || !f->block ||
      f->nv>FULL_MAX_VALUES || f->nb>FULL_MAX_BLOCKS || block>=f->nb) return 0;
  const AirBlock *b=&f->block[block];
  if (id<b->start || id>=b->end || b->end>f->nv) return 0;
  const AirValue *v=&f->v[id];
  if (!air_is_scalar_memory(v->op) || (unsigned)v->type>=AIR_TYPE_COUNT || !types[v->type] ||
      air_mem_has_unknown_mode(v) || (air_mem_is_volatile(v) && version!=AIR_TEXT_V3_1) ||
      v->c || (v->op==AIR_LOAD && v->b) || !text_memory_operand(f,b->start,id,v->a) ||
      (v->op==AIR_STORE && !text_memory_operand(f,b->start,id,v->b)) ||
      !air_volatile_mode_valid(f,v)) return 0;
  char record[96];
  int n=snprintf(record,sizeof record,"%u = %s %s %u %u 0 %d 0\n",
                  id,air_opcode_name(v->op),types[v->type],v->a,v->b,v->aux);
  if (n<=0 || (size_t)n>=sizeof record) return 0;
  if (out && cap>(size_t)n) memcpy(out,record,(size_t)n+1);
  return (size_t)n;
}

static int text_is_volatile_store(const AirFunction *f, unsigned id) {
  return f->v[id].op == AIR_STORE && air_mem_is_volatile(&f->v[id]);
}

/* The generic native validator accepts trusted legacy records and checks
 * index ranges. The versioned text extension does not expose a store's
 * placeholder ID as a produced value, including through call metadata. */
static const char *full_validate_volatile_results(Program *p) {
  const AirFunction *f = &p->f;
  for (unsigned k=0;k<f->nb;++k) {
    const AirBlock *b=&f->block[k];
    if (air_exit_has_value(b->exit) && text_is_volatile_store(f,b->result)) {
      p->line=(unsigned)b->line;
      return "volatile store has no result";
    }
    for (unsigned i=b->start;i<b->end;++i) {
      const AirValue *v=&f->v[i];
      int n=air_arity(v->op);
      int bad=(n>=1 && text_is_volatile_store(f,v->a)) ||
              (n>=2 && text_is_volatile_store(f,v->b)) ||
              (n>=3 && text_is_volatile_store(f,v->c));
      if (v->op==AIR_CALL) {
        const AirCall *call=&f->calls[v->aux];
        bad=(!call->is_short && text_is_volatile_store(f,v->a)) ||
            (call->has_vargc_val && text_is_volatile_store(f,call->vargc_val));
        for (unsigned j=0;!bad && j<call->nargs;++j)
          bad=text_is_volatile_store(f,f->call_args[call->arg_start+j].val);
      }
      if (bad) {
        p->line=(unsigned)v->line;
        return "volatile store has no result";
      }
    }
  }
  return NULL;
}

static const char *full_validate(Program *p) {
  AirFunction *f = &p->f;
  int volatile_store = 0;
  if (!f->nb || !p->sealed) return "missing block or final terminator";
  for (unsigned j=0;j<f->ncalls;j++) {
    const AirCall *c = &f->calls[j];
    if (c->arg_start > f->ncall_args || c->nargs > f->ncall_args-c->arg_start ||
        (c->is_short && c->short_data_idx < 0)) return "call argument range or relocation is invalid";
  }
  for (unsigned j=0;j<f->nb;j++) {
    const AirBlock *b = &f->block[j];
    if (b->exit == AIR_RET && b->result < f->nv &&
        (p->ret == AIR_F32 || f->v[b->result].type == AIR_F32) &&
        p->ret != f->v[b->result].type) return "f32 return type mismatch";
    for (unsigned i=b->start;i<b->end;i++) {
      const AirValue *v = &f->v[i];
      unsigned width = (unsigned)v->aux & 15;
      p->line = (unsigned)v->line;
      switch (v->op) {
      case AIR_ARG:
        if (v->imm >= f->argc || v->type != p->params[v->imm]) return "argument type or index mismatch";
        break;
      case AIR_PIN_GET: case AIR_PIN_SET: {
        int found=0;
        for (int k=0;k<f->npins;k++) found |= f->pin_regs[k] == v->aux;
        if (!found) return "physical register must be declared with pin";
        break;
      }
      case AIR_PIN_ADDR:
        if ((unsigned)v->aux >= (unsigned)f->npins) return "invalid pin index";
        break;
      case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
        if (v->aux < 0) return "negative data id";
        break;
      case AIR_ICMP: case AIR_FCMP:
        if ((unsigned)v->aux >= (v->op==AIR_FCMP ? AIR_CC_ULT : AIR_CC_UGE+1))
          return "invalid condition code";
        break;
      case AIR_SEXT: case AIR_ZEXT:
        if (v->aux != 1 && v->aux != 2 && v->aux != 4) return "invalid extension width";
        break;
      case AIR_X64_BSR32:case AIR_X64_BSR64:
        if (v->aux) return "invalid x64 bsr operand mode";
        break;
      case AIR_X64_BMI:case AIR_X64_TZCNT:
        if(!air_x64_bmi_mode_valid(v))return "invalid x64 bmi operand mode";
        break;
      case AIR_X64_ROR_IMM:
        if(!air_x64_ror_mode_valid(v->aux))return "invalid x64 rotate immediate";
        break;
      case AIR_X64_CTZ:
        if (v->aux != 4 && v->aux != 8) return "invalid x64 ctz width";
        break;
      case AIR_LOAD: case AIR_STORE:
        if (air_mem_has_unknown_mode(v)) return "unknown AIR memory mode bits";
        if (air_mem_is_volatile(v)) {
          if (p->version != AIR_TEXT_V3_1)
            return "volatile memory mode requires explicit 'air 3.1'";
          if (v->c || (v->op==AIR_LOAD && v->b) || !text_memory_operand(f,b->start,i,v->a) ||
              (v->op==AIR_STORE && !text_memory_operand(f,b->start,i,v->b)) ||
              !air_volatile_mode_valid(f,v)) return "invalid volatile memory operands or mode";
          volatile_store |= v->op == AIR_STORE;
        } else if (width!=1 && width!=2 && width!=4 && width!=8) {
          return "invalid memory width";
        }
        break;
      case AIR_ATOMIC_RMW:
        if (((v->aux >> 4) & 15) > 4 || (unsigned)v->aux > 0x148) return "invalid atomic operation";
        /* fall through */
      case AIR_BOUNDS_CHECK: case AIR_ATOMIC_CAS:
        if (width!=1 && width!=2 && width!=4 && width!=8) return "invalid memory width";
        break;
      case AIR_MEMSET_SMALL:
        if ((unsigned)v->aux > 255) return "invalid fill byte";
        /* fall through */
      case AIR_MEMCPY_SMALL: case AIR_MEMCMP_SMALL:
        if (!v->imm || v->imm > 128) return "small memory op needs a size from 1 to 128";
        break;
      case AIR_X64_ATOMIC_EXCHANGE: case AIR_X64_ATOMIC_LOAD: case AIR_X64_CRC32:
        if (!air_x64_atomic_mode_valid(v)) return "invalid x64 atomic memory width";
        break;
      case AIR_X64_SEG_LOAD: case AIR_X64_SEG_STORE:
        if (!air_x64_segment_mode_valid(v))
          return "invalid x64 segment or memory width";
        break;
      case AIR_SEG_LOAD:
        /* Traditional manifests may encode an unsigned disp32. Native TLS
         * slots also use negative signed displacements (e.g. on RV64). */
        if ((unsigned)v->aux > 1 || (v->imm > UINT32_MAX && v->imm < UINT64_MAX - INT32_MAX))
          return "invalid segment or offset";
        break;
      case AIR_BITOP:
        if ((unsigned)v->aux > 7) return "invalid bit operation";
        break;
      default: break;
      }
    }
  }
  if (!air_valid(f)) return "invalid AIR block, operand, or metadata reference";
  return volatile_store ? full_validate_volatile_results(p) : NULL;
}
