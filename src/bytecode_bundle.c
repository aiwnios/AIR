#include "bytecode_private.h"
#include "air/block_ir.h"
#include "interpret_bundle_private.h"

enum { HEADER = 20, FNHDR = 24, BLOCK = 13, VALUE = 27, CALL = 8, CALL_ARG = 4 };
/* Magic, major=1, minor=2, profile=3, required features=0. */
static const uint8_t prefix[] = {'A','I','R','B','C',13,10,26, 1,0,2,0,3,0,0,0};

/* Wire IDs (array index + 1), independent of native enum ordering. */
static const AirType types[] = {AIR_I64,AIR_U64,AIR_BOOL};
static const AirExit exits[] = {AIR_NEXT,AIR_RET,AIR_JMP,AIR_JNZ,AIR_TRAP};
#define BUNDLE_OP_TAGS(X) \
  X(1,NOP) X(2,ARG) X(3,IMM) X(4,COPY) X(5,VGET) X(6,VSET) \
  X(7,ZERO) X(8,NEG) X(9,BNOT) X(10,SEXT) X(11,ZEXT) \
  X(12,ADD) X(13,SUB) X(14,MUL) X(15,AND) X(16,OR) X(17,XOR) \
  X(18,SHL) X(19,SHR) X(20,SAR) X(21,ICMP) X(22,SELECT) X(23,CALL) \
  X(25,UDIV) X(26,UMOD) X(27,SDIV) X(28,SMOD)
static const AirCc cc[] = {AIR_CC_EQ,AIR_CC_NE,AIR_CC_SLT,AIR_CC_SLE,AIR_CC_SGT,
    AIR_CC_SGE,AIR_CC_ULT,AIR_CC_ULE,AIR_CC_UGT,AIR_CC_UGE};
#define TAGS(name, table, type) \
  static unsigned tag_##name(type value) { \
    for (unsigned i = 0; i < sizeof table / sizeof *table; ++i) \
      if (table[i] == value) return i + 1; \
    return 0; \
  } \
  static int untag_##name(uint32_t tag) { \
    return tag && tag <= sizeof table / sizeof *table ? (int)table[tag - 1] : -1; \
  }
TAGS(type, types, AirType)
TAGS(exit, exits, AirExit)
TAGS(cc, cc, AirCc)
#undef TAGS
static unsigned tag_op(AirOp value) {
  switch (value) {
#define ENCODE_CASE(tag, symbol) case AIR_##symbol: return tag;
    BUNDLE_OP_TAGS(ENCODE_CASE)
#undef ENCODE_CASE
    default: return 0;
  }
}
static int untag_op(uint32_t tag) {
  switch (tag) {
#define DECODE_CASE(tag, symbol) case tag: return AIR_##symbol;
    BUNDLE_OP_TAGS(DECODE_CASE)
#undef DECODE_CASE
    default: return -1;
  }
}
#undef BUNDLE_OP_TAGS

static uint64_t get(const uint8_t *p, unsigned n) {
  uint64_t v = 0;
  for (unsigned i = 0; i < n; ++i) v |= (uint64_t)p[i] << (8 * i);
  return v;
}

static void put(uint8_t *p, uint64_t v, unsigned n) {
  for (unsigned i = 0; i < n; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static AirBytecodeStatus fail(AirBytecodeError *error, AirBytecodeStatus status,
                              size_t offset, const char *message) {
  if (error) *error = (AirBytecodeError){status, offset, message};
  return status;
}

static int has_target(AirExit exit) { return exit == AIR_JMP || exit == AIR_JNZ; }
static int has_imm(AirOp op) { return op == AIR_ARG || op == AIR_IMM || op == AIR_VGET || op == AIR_VSET; }

/* These counts fit a single invariant: the sum across the bundle is
 * <= 16,384. Recurring tables and their products are then small. */
static size_t payload_size(const AirFunction *f) {
  return f->argc + f->nvars + (size_t)f->nb * BLOCK + (size_t)f->nv * VALUE +
         (size_t)f->ncalls * CALL + (size_t)f->ncall_args * CALL_ARG;
}

AirBytecodeStatus air_bytecode_bundle_encode(const AirScalarBundle *bundle,
                                             AirBytecodeBuffer *out,
                                             AirBytecodeError *error) {
  fail(error, AIR_BYTECODE_OK, SIZE_MAX, NULL);
  if (!bundle || !out || out->bytes || out->size)
    return fail(error, AIR_BYTECODE_INVALID, SIZE_MAX, "invalid bundle encode arguments");
  unsigned features = 0;
  size_t size = HEADER;
  for (size_t i = 0; i < bundle->nfuncs; ++i) {
    const AirFunction *f = &bundle->funcs[i].fn;
    size += FNHDR + payload_size(f);
    for (unsigned j = 0; j < f->nv; ++j) {
      /* The AIRBC wire record has no symbolic-immediate provenance field:
       * refuse instead of silently round-tripping it as an integer. */
      if (f->v[j].symbol_kind != AIR_SYMBOL_NONE)
        return fail(error, AIR_BYTECODE_UNSUPPORTED, SIZE_MAX,
                    "symbolic immediate is outside the AIRBC bundle profile");
      features |= air_bytecode_op_feature(f->v[j].op);
    }
  }
  uint8_t *bytes = calloc(size, 1);
  if (!bytes) return fail(error, AIR_BYTECODE_NO_MEMORY, SIZE_MAX, "cannot allocate bundle bytes");
  memcpy(bytes, prefix, sizeof prefix);
  put(bytes + 14, features, 2);
  put(bytes + 16, bundle->nfuncs, 2);
  uint8_t *p = bytes + HEADER;
  for (size_t i = 0; i < bundle->nfuncs; ++i) {
    const BundleFunction *bf = &bundle->funcs[i];
    const AirFunction *f = &bf->fn;
    p[0] = (uint8_t)f->argc;
    p[1] = (uint8_t)tag_type(bf->ret_type);
    put(p + 4, f->nv, 4); put(p + 8, f->nb, 4); put(p + 12, f->nvars, 4);
    put(p + 16, f->ncalls, 4); put(p + 20, f->ncall_args, 4);
    p += FNHDR;
    for (unsigned j = 0; j < f->argc; ++j) *p++ = (uint8_t)tag_type(bf->arg_types[j]);
    for (unsigned j = 0; j < f->nvars; ++j) *p++ = (uint8_t)tag_type(f->vars[j].type);
    for (unsigned j = 0; j < f->nb; ++j, p += BLOCK) {
      const AirBlock *b = &f->block[j];
      if (b->exit == AIR_JNZ && air_jnz_false(b, j) != j + 1u) {
        free(bytes);
        return fail(error, AIR_BYTECODE_UNSUPPORTED, SIZE_MAX,
                    "AIRBC bundle requires adjacent JNZ false target");
      }
      put(p, b->end - b->start, 4); p[4] = (uint8_t)tag_exit(b->exit);
      if (air_exit_has_value(b->exit)) put(p + 5, b->result - b->start, 4);
      if (has_target(b->exit)) put(p + 9, b->target, 4);
    }
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *b = &f->block[k];
      for (unsigned j = b->start; j < b->end; ++j, p += VALUE) {
        const AirValue *v = &f->v[j];
        int n = air_mode_arity(v->op, v->aux);
        put(p, tag_op(v->op), 2); p[2] = (uint8_t)tag_type(v->type);
        if (n > 0) put(p + 3, v->a - b->start, 4);
        if (n > 1) put(p + 7, v->b - b->start, 4);
        if (n > 2) put(p + 11, v->c - b->start, 4);
        if (v->op == AIR_ICMP) put(p + 15, tag_cc((AirCc)v->aux), 4);
        if (v->op == AIR_SEXT || v->op == AIR_ZEXT || v->op == AIR_CALL)
          put(p + 15, (unsigned)v->aux, 4);
        if (has_imm(v->op)) put(p + 19, v->imm, 8);
      }
    }
    for (unsigned j = 0; j < f->ncalls; ++j, p += CALL) {
      const AirCall *c = &f->calls[j];
      put(p, (unsigned)c->short_data_idx, 2); put(p + 2, c->nargs, 2);
      put(p + 4, c->arg_start, 4);
    }
    for (unsigned j = 0; j < f->ncall_args; ++j, p += CALL_ARG)
      put(p, f->call_args[j].val, CALL_ARG);
  }
  *out = (AirBytecodeBuffer){bytes, size};
  return AIR_BYTECODE_OK;
}

typedef struct {
  AirFunction f;
  AirType *args;
  AirType ret;
  const uint8_t *start;
} DecodedFn;

static void decode_free(DecodedFn *a, unsigned count) {
  if (!a) return;
  for (unsigned i = 0; i < count; ++i) {
    AirFunction *f = &a[i].f;
    free(a[i].args); free(f->v); free(f->block); free(f->vars);
    free(f->calls); free(f->call_args);
  }
  free(a);
}

static AirBytecodeStatus decode_records(DecodedFn *d, unsigned count,
                                        unsigned features, unsigned *seen_features,
                                        const uint8_t *base, AirBytecodeError *error) {
  AirFunction *f = &d->f;
  const uint8_t *p = d->start;
#define REJECT_AT(where, message) return fail(error, AIR_BYTECODE_INVALID, (size_t)((where)-base), message)
#define ALLOC(dst, n) do { \
    if ((n) && !((dst) = calloc(n, sizeof *(dst)))) \
      return fail(error, AIR_BYTECODE_NO_MEMORY, SIZE_MAX, "cannot allocate bundle records"); \
  } while (0)
  ALLOC(d->args, f->argc); ALLOC(f->vars, f->nvars); ALLOC(f->block, f->nb);
  ALLOC(f->v, f->nv); ALLOC(f->calls, f->ncalls); ALLOC(f->call_args, f->ncall_args);
#undef ALLOC
  for (unsigned j = 0; j < f->argc; ++j, ++p) {
    int t = untag_type(*p);
    if (t < 0) REJECT_AT(p, "unknown argument type tag");
    d->args[j] = (AirType)t;
  }
  for (unsigned j = 0; j < f->nvars; ++j, ++p) {
    int t = untag_type(*p);
    if (t < 0) REJECT_AT(p, "unknown slot type tag");
    f->vars[j].type = (AirType)t;
  }
  unsigned start = 0;
  for (unsigned k = 0; k < f->nb; ++k, p += BLOCK) {
    uint32_t n = (uint32_t)get(p, 4);
    if (n > f->nv - start) REJECT_AT(p, "block exceeds remaining value count");
    int exit = untag_exit(p[4]);
    if (exit < 0) REJECT_AT(p + 4, "unknown exit tag");
    uint32_t res = (uint32_t)get(p + 5,4), target = (uint32_t)get(p + 9,4);
    int has_value = air_exit_has_value((AirExit)exit);
    if (has_value ? res >= n : res != 0) REJECT_AT(p + 5, "invalid block-local result");
    if (has_target((AirExit)exit) ? target >= f->nb : target != 0)
      REJECT_AT(p + 9, "invalid block target");
    f->block[k] = (AirBlock){.start=start,.end=start+n,.exit=(AirExit)exit,
                            .result=has_value ? start+res : 0,.target=target};
    start += n;
  }
  if (start != f->nv) REJECT_AT(p, "block lengths do not account for all values");
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    for (unsigned j = b->start; j < b->end; ++j, p += VALUE) {
      int op = untag_op((uint32_t)get(p,2)), t = untag_type(p[2]);
      if (op < 0) REJECT_AT(p, "unknown bundle opcode");
      unsigned required = air_bytecode_op_feature((AirOp)op);
      if (required & ~features) REJECT_AT(p, air_bytecode_feature_error(required));
      *seen_features |= required;
      if (t < 0) REJECT_AT(p + 2, "unknown value type tag");
      uint32_t raw = (uint32_t)get(p + 15,4);
      int aux = 0;
      if (op == AIR_ICMP) {
        aux = untag_cc(raw);
        if (aux < 0) REJECT_AT(p + 15, "unknown comparison condition");
      } else if (op == AIR_SEXT || op == AIR_ZEXT) {
        if (raw != 1 && raw != 2 && raw != 4) REJECT_AT(p + 15, "invalid extension width");
        aux = (int)raw;
      } else if (op == AIR_CALL) {
        if (raw >= f->ncalls) REJECT_AT(p + 15, "invalid call record index");
        aux = (int)raw;
      } else if (raw) REJECT_AT(p + 15, "nonzero unused auxiliary field");
      unsigned arity = (unsigned)air_mode_arity((AirOp)op, aux), a[3] = {0};
      for (unsigned z = 0; z < 3; ++z) {
        const uint8_t *at = p + 3 + 4 * z;
        uint32_t v = (uint32_t)get(at,4);
        if (z < arity ? v >= j - b->start : v != 0)
          REJECT_AT(at, "invalid block-local operand");
        if (z < arity) a[z] = b->start + v;
      }
      uint64_t imm = get(p + 19,8);
      if (!has_imm((AirOp)op) && imm) REJECT_AT(p + 19, "nonzero unused immediate");
      f->v[j] = (AirValue){.op=(AirOp)op,.type=(AirType)t,.a=a[0],.b=a[1],.c=a[2],
                           .aux=aux,.imm=imm};
    }
  }
  for (unsigned j = 0; j < f->ncalls; ++j, p += CALL) {
    unsigned target = (unsigned)get(p,2), nargs = (unsigned)get(p+2,2);
    uint32_t off = (uint32_t)get(p+4,4);
    if (target >= count) REJECT_AT(p, "direct call target outside bundle");
    if (off > f->ncall_args || nargs > f->ncall_args - off)
      REJECT_AT(p + 4, "call argument slice outside table");
    f->calls[j] = (AirCall){.is_short=1,.short_data_idx=(int)target,.nargs=nargs,.arg_start=off};
  }
  for (unsigned j = 0; j < f->ncall_args; ++j, p += CALL_ARG)
    f->call_args[j].val = (uint32_t)get(p,CALL_ARG);
#undef REJECT_AT
  return AIR_BYTECODE_OK;
}

AirScalarBundle *air_bytecode_bundle_decode(const void *input, size_t size,
                                            AirBytecodeError *error) {
  fail(error, AIR_BYTECODE_OK, SIZE_MAX, NULL);
  const uint8_t *bytes = input;
  DecodedFn *a = NULL;
  AirScalarBundle *bundle = NULL;
  unsigned count = 0;
#define REJECT(status, offset, message) \
  do { fail(error, AIR_BYTECODE_##status, (offset), (message)); goto done; } while (0)
  if (size > AIR_BYTECODE_MAX_BYTES) REJECT(LIMIT, 0, "input exceeds byte limit");
  if (!bytes || size < HEADER) REJECT(INVALID, 0, "short bundle header");
  if (memcmp(bytes, prefix, 8)) REJECT(INVALID, 0, "bad AIRBC magic");
  if (memcmp(bytes + 8, prefix + 8, 4)) REJECT(VERSION, 8, "expected AIRBC version 1.2");
  unsigned features = (unsigned)get(bytes + 14, 2);
  if (memcmp(bytes + 12, prefix + 12, 2) || (features & ~AIR_BYTECODE_SUPPORTED_FEATURES))
    REJECT(UNSUPPORTED, 12, "invalid bundle profile or features");
  count = (unsigned)get(bytes + 16,2);
  if (!count || count > AIR_SCALAR_BUNDLE_MAX_FUNCS) REJECT(LIMIT, 16, "invalid bundle function count");
  if (get(bytes + 18,2)) REJECT(INVALID, 18, "nonzero bundle reserved field");

  a = calloc(count, sizeof *a);
  if (!a) REJECT(NO_MEMORY, SIZE_MAX, "cannot allocate function descriptors");

  /* Preflight all section lengths and cumulative resource limits before
   * allocating per-function tables or walking instruction records. */
  unsigned room = AIR_SCALAR_BUNDLE_MAX_RECORDS;
  size_t cursor = HEADER;
  for (unsigned i = 0; i < count; ++i) {
    if (size - cursor < FNHDR) REJECT(INVALID, cursor, "short function header");
    const uint8_t *p = bytes + cursor;
    if (get(p + 2,2)) REJECT(INVALID, cursor + 2, "nonzero function reserved field");
    int ret = untag_type(p[1]);
    if (ret < 0) REJECT(INVALID, cursor + 1, "unknown return type tag");
    a[i].ret = (AirType)ret;
    AirFunction *f = &a[i].f;
    f->argc = p[0];
    uint32_t counts[] = {f->argc,(uint32_t)get(p+4,4),(uint32_t)get(p+8,4),
      (uint32_t)get(p+12,4),(uint32_t)get(p+16,4),(uint32_t)get(p+20,4)};
    for (unsigned j = 0; j < sizeof counts / sizeof *counts; ++j) {
      if (counts[j] > room) REJECT(LIMIT, cursor, "aggregate bundle record limit exceeded");
      room -= counts[j];
    }
    f->nv = counts[1]; f->nb = counts[2]; f->nvars = counts[3];
    f->ncalls = counts[4]; f->ncall_args = counts[5];
    if (!f->nb) REJECT(INVALID, cursor + 8, "function has no entry block");
    if (f->argc > AIR_SCALAR_BUNDLE_MAX_ARGS || f->ncalls > AIR_SCALAR_BUNDLE_MAX_CALLS ||
        f->ncall_args > AIR_SCALAR_BUNDLE_MAX_CALL_ARGS)
      REJECT(LIMIT, cursor, "function record limit exceeded");
    cursor += FNHDR;
    a[i].start = bytes + cursor;
    size_t n = payload_size(f);
    if (n > size - cursor) REJECT(INVALID, size, "short function payload");
    cursor += n;
  }
  if (cursor != size) REJECT(INVALID, cursor, "trailing bundle bytes");

  unsigned seen_features = 0;
  AirScalarBundleFn desc[AIR_SCALAR_BUNDLE_MAX_FUNCS];
  for (unsigned i = 0; i < count; ++i) {
    if (decode_records(&a[i], count, features, &seen_features, bytes, error) != AIR_BYTECODE_OK) goto done;
    desc[i] = (AirScalarBundleFn){.function=&a[i].f,.arg_types=a[i].args,.ret_type=a[i].ret};
  }
  if (features != seen_features)
    REJECT(INVALID, 14, "unused required feature bit");
  AirInterpretStatus st;
  bundle = air_scalar_bundle_create(desc, count, &st);
  if (!bundle) {
    if (st == AIR_INTERPRET_NO_MEMORY) REJECT(NO_MEMORY, SIZE_MAX, "cannot own decoded bundle");
    if (st == AIR_INTERPRET_UNSUPPORTED) REJECT(UNSUPPORTED, SIZE_MAX, "outside scalar bundle profile");
    REJECT(INVALID, SIZE_MAX, "bundle failed direct-call or scalar validation");
  }

done:
  decode_free(a, count);
  return bundle;
#undef REJECT
}
