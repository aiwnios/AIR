#include "bytecode_private.h"
#include "air/block_ir.h"
#include "scalar_profile.h"

enum { HEADER_SIZE = 32, SLOT_SIZE = 1, BLOCK_SIZE = 13, VALUE_SIZE = 27,
       WIRE_PROFILE = 1, MEMORY_PROFILE = 2, MEMORY_HEADER_SIZE = 36 };
_Static_assert(WIRE_PROFILE == (int)AIR_INTERPRET_PROFILE, "AIRBC 1.0 requires scalar profile 1");
static const uint8_t magic[] = {'A','I','R','B','C',13,10,26};


/* Wire values are intentionally unrelated to C enum ordering. Never change
 * a published tag; a new format/profile is required to change its meaning. */
#define TYPE_TAGS(X) X(1,I64) X(2,U64) X(3,BOOL)
#define EXIT_TAGS(X) X(1,NEXT) X(2,RET) X(3,JMP) X(4,JNZ) X(5,TRAP)
#define OP_TAGS(X) \
  X(1,NOP) X(2,ARG) X(3,IMM) X(4,COPY) X(5,VGET) X(6,VSET) \
  X(7,ZERO) X(8,NEG) X(9,BNOT) X(10,SEXT) X(11,ZEXT) \
  X(12,ADD) X(13,SUB) X(14,MUL) X(15,AND) X(16,OR) X(17,XOR) \
  X(18,SHL) X(19,SHR) X(20,SAR) X(21,ICMP) X(22,SELECT) X(23,LOAD) X(24,STORE) \
  X(25,UDIV) X(26,UMOD) X(27,SDIV) X(28,SMOD) X(29,MEMCHR) X(30,STRLEN)
#define CC_TAGS(X) \
  X(1,CC_EQ) X(2,CC_NE) X(3,CC_SLT) X(4,CC_SLE) X(5,CC_SGT) \
  X(6,CC_SGE) X(7,CC_ULT) X(8,CC_ULE) X(9,CC_UGT) X(10,CC_UGE)
#define ENCODE_CASE(tag, symbol) case AIR_##symbol: return tag;
#define DECODE_CASE(tag, symbol) case tag: return AIR_##symbol;
#define MAKE_TAG_CONVERTERS(name, values) \
  static unsigned encode_##name(int x) { \
    switch (x) { values(ENCODE_CASE) default: return 0; } \
  } \
  static int decode_##name(unsigned x) { \
    switch (x) { values(DECODE_CASE) default: return -1; } \
  }
MAKE_TAG_CONVERTERS(type, TYPE_TAGS)
MAKE_TAG_CONVERTERS(exit, EXIT_TAGS)
MAKE_TAG_CONVERTERS(op, OP_TAGS)
MAKE_TAG_CONVERTERS(cc, CC_TAGS)
#undef MAKE_TAG_CONVERTERS
#undef ENCODE_CASE
#undef DECODE_CASE
#undef TYPE_TAGS
#undef EXIT_TAGS
#undef OP_TAGS
#undef CC_TAGS

static uint64_t get_le(const uint8_t *p, unsigned bytes) {
  uint64_t v = 0;
  for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)p[i] << (8 * i);
  return v;
}

static void put_le(uint8_t *p, unsigned bytes, uint64_t v) {
  for (unsigned i = 0; i < bytes; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static int size_add(size_t *size, uint32_t count, size_t width) {
  if (count > (SIZE_MAX - *size) / width) return 0;
  *size += (size_t)count * width;
  return 1;
}

static int fits_counts(uint32_t argc, uint32_t nvars, uint32_t nb, uint32_t nv) {
  return argc <= AIR_BYTECODE_MAX_ARGS && nvars <= AIR_BYTECODE_MAX_SLOTS &&
         nb <= AIR_BYTECODE_MAX_BLOCKS && nv <= AIR_BYTECODE_MAX_VALUES;
}

static size_t wire_size(size_t header_size, uint32_t nvars, uint32_t nb, uint32_t nv) {
  size_t size = header_size;
  if (!size_add(&size, nvars, SLOT_SIZE) || !size_add(&size, nb, BLOCK_SIZE) ||
      !size_add(&size, nv, VALUE_SIZE) || size > AIR_BYTECODE_MAX_BYTES)
    return 0;
  return size;
}

static AirBytecodeStatus fail(AirBytecodeError *error, AirBytecodeStatus status,
                              size_t offset, const char *message) {
  if (error) *error = (AirBytecodeError){status, offset, message};
  return status;
}

static AirBytecodeStatus verify(const AirFunction *f, size_t guest_bytes, AirBytecodeError *error) {
  switch (air_scalar_validate_memory(f, guest_bytes)) {
  case AIR_INTERPRET_OK: return AIR_BYTECODE_OK;
  case AIR_INTERPRET_UNSUPPORTED:
    return fail(error, AIR_BYTECODE_UNSUPPORTED, SIZE_MAX, "outside requested AIRBC profile");
  default:
    return fail(error, AIR_BYTECODE_INVALID, SIZE_MAX, "failed AIRBC IR validation");
  }
}

static int has_target(AirExit exit) { return exit == AIR_JMP || exit == AIR_JNZ; }
static int has_imm(AirOp op) { return op == AIR_ARG || op == AIR_IMM || op == AIR_VGET || op == AIR_VSET; }

static int memory_op(AirOp op) { return op == AIR_LOAD || op == AIR_STORE; }

static AirBytecodeStatus encode(const AirFunction *f, size_t guest_bytes, AirBytecodeBuffer *out,
                                      AirBytecodeError *error) {
  fail(error, AIR_BYTECODE_OK, SIZE_MAX, NULL);
  if (!f || !out || out->bytes || out->size)
    return fail(error, AIR_BYTECODE_INVALID, SIZE_MAX, "invalid encoder arguments");
  if (!fits_counts(f->argc, f->nvars, f->nb, f->nv))
    return fail(error, AIR_BYTECODE_LIMIT, SIZE_MAX, "too many AIR records");
  size_t header_size = guest_bytes ? MEMORY_HEADER_SIZE : HEADER_SIZE;
  size_t size = wire_size(header_size, f->nvars, f->nb, f->nv);
  if (!size) return fail(error, AIR_BYTECODE_LIMIT, SIZE_MAX, "encoded size exceeds limit");
  AirBytecodeStatus status = verify(f, guest_bytes, error);
  if (status != AIR_BYTECODE_OK) return status;
  /* Profile 1 has no guest memory, and its decoder rejects MEMCHR/STRLEN
   * even though the in-memory scalar profile can represent them. Refuse
   * here instead of writing a file that cannot be decoded back. */
  if (!guest_bytes) {
    for (unsigned i = 0; i < f->nv; ++i)
      if (f->v[i].op == AIR_MEMCHR || f->v[i].op == AIR_STRLEN)
        return fail(error, AIR_BYTECODE_UNSUPPORTED, SIZE_MAX,
                    "memory operation outside requested AIRBC profile");
  }

  unsigned features = 0;
  for (unsigned i = 0; i < f->nv; ++i)
    features |= air_bytecode_op_feature(f->v[i].op);

  /* Native/in-memory scalar operations may have no published wire tag.
   * Do not write tag zero: the owning decoder cannot admit such a record. */
  for (unsigned i=0;i<f->nv;++i)
    if(!encode_op(f->v[i].op))
      return fail(error,AIR_BYTECODE_UNSUPPORTED,SIZE_MAX,
                  "operation has no AIRBC wire tag");

  /* The AIRBC record has no provenance field. Refuse a symbolic immediate
   * rather than silently round-tripping it as an ordinary integer. */
  for (unsigned i = 0; i < f->nv; ++i)
    if (f->v[i].symbol_kind != AIR_SYMBOL_NONE)
      return fail(error, AIR_BYTECODE_UNSUPPORTED, SIZE_MAX,
                  "symbolic immediate is outside the AIRBC profile");

  uint8_t *bytes = calloc(size, 1);
  if (!bytes) return fail(error, AIR_BYTECODE_NO_MEMORY, SIZE_MAX, "cannot allocate encoded bytes");
  memcpy(bytes, magic, sizeof magic);
  put_le(bytes + 8, 2, 1);          /* major */
  put_le(bytes + 10, 2, guest_bytes ? 1 : 0); /* minor */
  put_le(bytes + 12, 2, guest_bytes ? MEMORY_PROFILE : WIRE_PROFILE);
  put_le(bytes + 14, 2, features);
  put_le(bytes + 16, 4, f->argc);
  put_le(bytes + 20, 4, f->nvars);
  put_le(bytes + 24, 4, f->nb);
  put_le(bytes + 28, 4, f->nv);
  if (guest_bytes) put_le(bytes + HEADER_SIZE, 4, guest_bytes);
  uint8_t *slot = bytes + header_size;
  for (unsigned i = 0; i < f->nvars; ++i) slot[i] = (uint8_t)encode_type(f->vars[i].type);
  uint8_t *br = slot + f->nvars;
  uint8_t *record = br + (size_t)f->nb * BLOCK_SIZE;
  for (unsigned k = 0; k < f->nb; ++k, br += BLOCK_SIZE) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JNZ && air_jnz_false(b, k) != k + 1u) {
      free(bytes);
      return fail(error, AIR_BYTECODE_UNSUPPORTED, SIZE_MAX,
                  "AIRBC requires adjacent JNZ false target");
    }
    put_le(br, 4, b->end - b->start);
    br[4] = (uint8_t)encode_exit(b->exit);
    if (air_exit_has_value(b->exit)) put_le(br + 5, 4, b->result - b->start);
    if (has_target(b->exit)) put_le(br + 9, 4, b->target);
    for (unsigned i = b->start; i < b->end; ++i, record += VALUE_SIZE) {
      const AirValue *v = &f->v[i];
      int arity = air_mode_arity(v->op, v->aux);
      put_le(record, 2, encode_op(v->op));
      record[2] = (uint8_t)encode_type(v->type);
      if (arity > 0) put_le(record + 3, 4, v->a - b->start);
      if (arity > 1) put_le(record + 7, 4, v->b - b->start);
      if (arity > 2) put_le(record + 11, 4, v->c - b->start);
      if (v->op == AIR_ICMP) put_le(record + 15, 4, encode_cc(v->aux));
      if (v->op == AIR_SEXT || v->op == AIR_ZEXT || memory_op(v->op))
        put_le(record + 15, 4, (unsigned)v->aux);
      if (has_imm(v->op)) put_le(record + 19, 8, v->imm);
    }
  }
  *out = (AirBytecodeBuffer){bytes, size};
  return status;
}

AirBytecodeStatus air_bytecode_encode(const AirFunction *f, AirBytecodeBuffer *out,
                                      AirBytecodeError *error) {
  return encode(f, 0, out, error);
}

AirBytecodeStatus air_bytecode_encode_memory(const AirFunction *f, size_t guest_bytes,
                                             AirBytecodeBuffer *out,
                                             AirBytecodeError *error) {
  if (!guest_bytes || guest_bytes > AIR_BYTECODE_MAX_GUEST_BYTES)
    return fail(error, AIR_BYTECODE_LIMIT, SIZE_MAX, "guest size outside memory profile bounds");
  return encode(f, guest_bytes, out, error);
}

void air_bytecode_buffer_dispose(AirBytecodeBuffer *buffer) {
  if (!buffer) return;
  free(buffer->bytes);
  *buffer = (AirBytecodeBuffer){0};
}

void air_bytecode_program_free(AirBytecodeProgram *program) {
  if (!program) return;
  AirFunction *f = &program->function;
  free(f->v);
  free(f->block);
  free(f->vars);
  free(f->param_f64);
  free(program);
}

const AirFunction *air_bytecode_function(const AirBytecodeProgram *program) {
  return program && !program->guest_bytes ? &program->function : NULL;
}

const AirFunction *air_bytecode_guest_function(const AirBytecodeProgram *program) {
  return program ? &program->function : NULL;
}

size_t air_bytecode_guest_size(const AirBytecodeProgram *program) {
  return program ? program->guest_bytes : 0;
}

static void *alloc_records(size_t count, size_t width) {
  return count && count <= SIZE_MAX / width ? calloc(count, width) : NULL;
}

AirBytecodeProgram *air_bytecode_decode(const void *input, size_t size,
                                        AirBytecodeError *error) {
  fail(error, AIR_BYTECODE_OK, SIZE_MAX, NULL);
  const uint8_t *bytes = input;
  AirBytecodeProgram *p = NULL;
#define REJECT(status, offset, message) \
  do { fail(error, AIR_BYTECODE_##status, (offset), (message)); goto reject; } while (0)
  if (size > AIR_BYTECODE_MAX_BYTES) REJECT(LIMIT, 0, "input exceeds size limit");
  if (!bytes || size < HEADER_SIZE) REJECT(INVALID, 0, "short bytecode header");
  if (memcmp(bytes, magic, sizeof magic)) REJECT(INVALID, 0, "bad AIRBC magic");
  unsigned minor = (unsigned)get_le(bytes + 10, 2);
  if (get_le(bytes + 8, 2) != 1 || minor > 1)
    REJECT(VERSION, 8, "unsupported AIRBC version");
  unsigned profile = (unsigned)get_le(bytes + 12, 2);
  unsigned features = (unsigned)get_le(bytes + 14, 2);
  if (profile != (minor ? MEMORY_PROFILE : WIRE_PROFILE) ||
      (features & ~AIR_BYTECODE_SUPPORTED_FEATURES))
    REJECT(UNSUPPORTED, 12, "unknown profile or required features");
  size_t guest_bytes = 0;
  size_t header_size = minor ? MEMORY_HEADER_SIZE : HEADER_SIZE;
  if (minor) {
    if (size < header_size) REJECT(INVALID, size, "short memory profile header");
    uint32_t declared = (uint32_t)get_le(bytes + HEADER_SIZE, 4);
    if (!declared || declared > AIR_BYTECODE_MAX_GUEST_BYTES)
      REJECT(LIMIT, HEADER_SIZE, "guest size outside memory profile bounds");
    guest_bytes = declared;
  }

  uint32_t argc = (uint32_t)get_le(bytes + 16, 4);
  uint32_t nvars = (uint32_t)get_le(bytes + 20, 4);
  uint32_t nb = (uint32_t)get_le(bytes + 24, 4);
  uint32_t nv = (uint32_t)get_le(bytes + 28, 4);
  if (!fits_counts(argc, nvars, nb, nv)) REJECT(LIMIT, 16, "too many AIR records");
  if (!nb) REJECT(INVALID, 24, "no entry block");
  size_t expected = wire_size(header_size, nvars, nb, nv);
  if (!expected) REJECT(LIMIT, 16, "decoded size exceeds limit");
  if (size != expected)
    REJECT(INVALID, size < expected ? size : expected, "size does not match record counts");

  p = calloc(1, sizeof *p);
  if (!p) REJECT(NO_MEMORY, SIZE_MAX, "cannot allocate bytecode program");
  p->guest_bytes = guest_bytes;
  AirFunction *f = &p->function;
  f->argc = f->param_cap = argc;
  f->nvars = f->varcap = nvars;
  f->nv = f->vcap = nv;
  f->nb = f->bcap = nb;
  f->param_f64 = alloc_records(argc, sizeof *f->param_f64);
  f->vars = alloc_records(nvars, sizeof *f->vars);
  f->block = alloc_records(nb, sizeof *f->block);
  f->v = alloc_records(nv, sizeof *f->v);
  if ((argc && !f->param_f64) || (nvars && !f->vars) || !f->block || (nv && !f->v))
    REJECT(NO_MEMORY, SIZE_MAX, "cannot allocate IR arrays");

  const uint8_t *slot = bytes + header_size;
  for (unsigned i = 0; i < nvars; ++i) {
    int ty = decode_type(slot[i]);
    if (ty < 0) REJECT(INVALID, header_size + i, "unknown slot type");
    f->vars[i].type = (AirType)ty;
  }

  const uint8_t *br = slot + nvars;
  const uint8_t *record = br + (size_t)nb * BLOCK_SIZE;
  unsigned start = 0;
  unsigned seen_features = 0;
  for (unsigned k = 0; k < nb; ++k, br += BLOCK_SIZE) {
    size_t off = (size_t)(br - bytes);
    uint32_t count = (uint32_t)get_le(br, 4);
    if (count > nv - start) REJECT(INVALID, off, "block exceeds remaining value count");
    int exit = decode_exit(br[4]);
    if (exit < 0) REJECT(INVALID, off + 4, "unknown terminator");
    uint32_t result = (uint32_t)get_le(br + 5, 4), target = (uint32_t)get_le(br + 9, 4);
    int has_value = air_exit_has_value((AirExit)exit);
    if (has_value ? result >= count : result != 0)
      REJECT(INVALID, off + 5, "invalid or unused terminator value");
    if (has_target((AirExit)exit) ? target >= nb : target != 0)
      REJECT(INVALID, off + 9, "invalid or unused branch target");
    if ((exit == AIR_NEXT || exit == AIR_JNZ) && k + 1 == nb)
      REJECT(INVALID, off + 4, "no fallthrough block");
    f->block[k] = (AirBlock){.start=start, .end=start + count, .exit=(AirExit)exit,
                            .result=has_value ? start + result : 0, .target=target};

    for (unsigned i = 0; i < count; ++i, record += VALUE_SIZE) {
      off = (size_t)(record - bytes);
      int op = decode_op((unsigned)get_le(record, 2));
      if (op < 0 || (!guest_bytes && (memory_op((AirOp)op) || op == AIR_MEMCHR || op == AIR_STRLEN)))
        REJECT(INVALID, off, "unknown instruction opcode for profile");
      unsigned required = air_bytecode_op_feature((AirOp)op);
      if (required & ~features) REJECT(INVALID, off, air_bytecode_feature_error(required));
      seen_features |= required;
      int type = decode_type(record[2]);
      if (type < 0) REJECT(INVALID, off + 2, "unknown result type");
      uint32_t wire_aux = (uint32_t)get_le(record + 15, 4);
      int aux = 0;
      if (op == AIR_ICMP) {
        aux = decode_cc(wire_aux);
        if (aux < 0) REJECT(INVALID, off + 15, "unknown integer condition");
      } else if (op == AIR_SEXT || op == AIR_ZEXT) {
        if (wire_aux != 1 && wire_aux != 2 && wire_aux != 4)
          REJECT(INVALID, off + 15, "invalid extension width");
        aux = (int)wire_aux;
      } else if (memory_op((AirOp)op)) {
        if (wire_aux != 1 && wire_aux != 2 && wire_aux != 4 && wire_aux != 8)
          REJECT(INVALID, off + 15, "invalid guest memory access width");
        aux = (int)wire_aux;
      } else if (wire_aux) {
        REJECT(INVALID, off + 15, "nonzero unused auxiliary field");
      }
      unsigned arity = (unsigned)air_mode_arity((AirOp)op, aux);
      unsigned args[3] = {0};
      for (unsigned j = 0; j < 3; ++j) {
        size_t field = 3 + j * 4;
        uint32_t arg = (uint32_t)get_le(record + field, 4);
        if (j < arity ? arg >= i : arg != 0)
          REJECT(INVALID, off + field, "invalid or unused block-local operand");
        if (j < arity) args[j] = start + arg;
      }
      uint64_t imm = get_le(record + 19, 8);
      if ((!has_imm((AirOp)op) && imm) || (op == AIR_ARG && imm >= argc) ||
          ((op == AIR_VSET || op == AIR_VGET) && imm >= nvars))
        REJECT(INVALID, off + 19, "invalid or unused immediate");
      f->v[start + i] = (AirValue){.op=(AirOp)op, .type=(AirType)type,
          .a=args[0], .b=args[1], .c=args[2], .aux=aux, .imm=imm};
    }
    start += count;
  }
  if (start != nv) REJECT(INVALID, size, "blocks do not consume all instructions");
  if (features != seen_features)
    REJECT(INVALID, 14, "unused required feature bit");
  if (verify(f, guest_bytes, error) != AIR_BYTECODE_OK) goto reject;
  p->validated = 1;
  return p;

reject:
  air_bytecode_program_free(p);
  return NULL;
#undef REJECT
}
