/* Per-call-site Wasm type indices: the type section is deduped by signature
 * and call_indirect references the callee's type, not the caller's. */
#include "air/air.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define V(o,x,y,i,m) {.op=AIR_##o,.type=AIR_U64,.a=x,.b=y,.imm=i,.aux=m}

static AirType sig_one[] = {AIR_I64};
static AirType sig_two[] = {AIR_I64, AIR_I64};

static int resolve(void *ctx, const AirFunction *f, unsigned vid,
                   const AirCall *call, AirWasmCallSig *out) {
  (void)call;
  const AirValue *callee = &f->v[f->v[vid].a];
  if (callee->op != AIR_IMM) return 0;
  if (callee->imm == 100) {
    if (ctx) return 0; /* The caller signature is type zero. */
    out->nparams = 1; out->params = sig_one; out->ret = AIR_I64; return 1;
  }
  if (callee->imm == 200) {
    out->nparams = 2; out->params = sig_two; out->ret = AIR_I64; return 1;
  }
  return 0;
}

static unsigned uleb(const uint8_t *p, size_t size, size_t *at) {
  unsigned v = 0, shift = 0;
  while (*at < size) {
    unsigned b = p[(*at)++];
    v |= (b & 0x7f) << shift;
    if (!(b & 0x80)) return v;
    shift += 7;
  }
  assert(0 && "truncated LEB");
  return 0;
}

typedef struct { unsigned params, ret; } ParsedType;

static unsigned parse_types(const uint8_t *p, size_t size,
                            ParsedType *out, unsigned cap) {
  size_t at = 8;
  while (at + 2 <= size) {
    unsigned id = p[at++];
    unsigned len = uleb(p, size, &at);
    size_t end = at + len;
    if (id == 1) {
      unsigned count = uleb(p, size, &at);
      assert(count <= cap);
      for (unsigned t = 0; t < count; ++t) {
        assert(p[at++] == 0x60);
        out[t].params = uleb(p, size, &at);
        at += out[t].params; /* valtypes are one byte */
        out[t].ret = uleb(p, size, &at);
        at += out[t].ret;
      }
      return count;
    }
    at = end;
  }
  assert(0 && "no type section");
  return 0;
}

static unsigned parse_call_types(const uint8_t *p, size_t size,
                                 unsigned *out, unsigned cap) {
  size_t at = 8;
  while (at + 2 <= size) {
    unsigned id = p[at++];
    unsigned len = uleb(p, size, &at);
    size_t end = at + len;
    if (id != 10) { at = end; continue; }
    unsigned bodies = uleb(p, size, &at);
    assert(bodies == 1);
    unsigned body_len = uleb(p, size, &at);
    size_t body_end = at + body_len;
    unsigned local_groups = uleb(p, size, &at);
    for (unsigned g = 0; g < local_groups; ++g) {
      uleb(p, size, &at);
      at++;
    }
    unsigned n = 0;
    while (at < body_end) {
      unsigned op = p[at++];
      switch (op) {
      case 0x20: case 0x21: case 0x22: case 0x0c: case 0x0d: case 0x10:
        uleb(p, size, &at); break;
      case 0x41: case 0x42: {
        while (at < body_end && (p[at++] & 0x80)) {}
        break;
      }
      case 0x11: {
        unsigned type = uleb(p, size, &at);
        uleb(p, size, &at); /* table */
        assert(n < cap);
        out[n++] = type;
        break;
      }
      case 0x04: at++; break; /* if with a one-byte block type */
      case 0x00: case 0x5a: case 0x0b: case 0x0f: case 0x05: case 0x1a:
      case 0x7c: case 0x7d: case 0x7e: case 0x7f: case 0x80:
      case 0x50: case 0x45: case 0x1b: case 0xa7: case 0xad:
        break;
      default:
        fprintf(stderr, "unexpected wasm opcode 0x%02x\\n", op);
        assert(0);
      }
    }
    return n;
  }
  assert(0 && "no code section");
  return 0;
}

static void check(int with_resolver, const char *path) {
  AirValue v[] = {
    V(ARG, 0, 0, 0, 0),   /* 0: arg0 */
    V(IMM, 0, 0, 100, 0), /* 1: callee address */
    V(CALL, 1, 0, 0, 0),  /* 2: call id 0, callee 1 */
    V(IMM, 0, 0, 200, 0), /* 3: callee address */
    V(CALL, 3, 0, 0, 1),  /* 4: call id 1, callee 3 */
    V(CALL, 3, 0, 0, 1),  /* 5: same signature as 4 */
    V(ADD, 2, 4, 0, 0),   /* 6 */
    V(ADD, 6, 5, 0, 0),   /* 7 */
  };
  AirBlock b = {.start = 0, .end = 8, .exit = AIR_RET, .result = 7};
  AirCall calls[] = {
    {.arg_start = 0, .nargs = 1},
    {.arg_start = 1, .nargs = 2},
    {.arg_start = 3, .nargs = 2},
  };
  AirCallArg args[] = {{.val = 0}, {.val = 0}, {.val = 0}, {.val = 0}, {.val = 0}};
  uint8_t abi[] = {0};
  AirFunction f = {.v = v, .nv = 8, .block = &b, .nb = 1, .argc = 1,
                   .param_f64 = abi, .calls = calls, .ncalls = 3,
                   .call_args = args, .ncall_args = 5};
  AirWasmJitOptions opt = {0};
  if (with_resolver) opt.call_signature = resolve;
  if (with_resolver == 2) opt.call_signature_ctx = &opt;
  AirMachineCode code = {0};
  AirRelocs rel = {0};
  AirCompileError err = {0};
  int ok=air_compile_wasm_module(&f, 1, &code, &rel, &err, &opt);
  if (!with_resolver) {
    /* Ordinary modules never use the HolyC call-table default implicitly. */
    assert(!ok && !rel.count && !rel.items && !code.bytes && !code.size);
    return;
  }
  if (!ok) {
    fprintf(stderr, "compile failed: %s\n", err.message ? err.message : "?");
    assert(0);
  }
  assert(!rel.count && !rel.items);
  ParsedType types[8] = {0};
  unsigned ntypes = parse_types(code.bytes, code.size, types, 8);
  unsigned calltypes[8] = {0};
  unsigned ncalls = parse_call_types(code.bytes, code.size, calltypes, 8);
  assert(ncalls == 3 && ntypes == 2);
  assert(types[0].params == 1 && types[0].ret == 1);
  assert(types[1].params == 2 && types[1].ret == 1);
  assert(calltypes[0] == 0 && calltypes[1] == 1 && calltypes[2] == 1);
  if (path) {
    /* Not inside assert(): a Release build (NDEBUG) would remove the write
     * and leave an empty file that still "passes". */
    FILE *out=fopen(path,"wb");
    if (!out) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    if (fwrite(code.bytes,1,code.size,out)!=code.size) {
      fprintf(stderr, "short write to %s\n", path);
      fclose(out);
      exit(1);
    }
    if (fclose(out)) { fprintf(stderr, "cannot close %s\n", path); exit(1); }
  }
  air_machine_code_dispose(&code);
}

int main(int argc, char **argv) {
  check(0, NULL);
  check(1, argc>1?argv[1]:NULL);
  check(2, NULL);
  puts("AIR_WASM_TYPES_PASS");
  return 0;
}
