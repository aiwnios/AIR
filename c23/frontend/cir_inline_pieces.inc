/* Collapse a straight-line by-value SIMD wrapper into its native lane pieces.
 * This is a bounded symbolic copy proof, not an instruction-name heuristic.
 * Each initialized 16-byte piece is either an immutable by-value input or
 * the result of a specific packed operation. Only private storage is writable.
 * Unknown addresses, partial pieces, uninitialized data, calls and escaping
 * pointers decline without modifying the body. Raw register ABI and argument
 * byte layout remain those of the original function, including SSE2 sret. */
static bool cir_inline_packed_pair(CirFn *f) {
  enum { N = CIR_INLINE_MAX_IDS + 1 };
  typedef struct {
    uint8_t base, off, sz, writable, p[2];
  } Home;
  Home h[N] = {0};
  uint8_t known[N] = {0}, seen[N] = {0}, src[2][2] = {{0}};
  uint64_t val[N] = {0};
  CirInst lanes[2], prm[2];
  unsigned nops = 0, param_mask = 0;
  uint8_t ret[2] = {0};
  CirType ptr = {0};
  if (!f || !f->internal || f->noipa || f->noinline || f->weak || f->section || f->len != 1 ||
      f->ninline_homes || f->nparams != 2 || f->variadic || f->ms_abi || f->has_alloca ||
      f->gnu_setjmp || f->next_id > N || !f->next_id || f->result.kind != CIR_AGG ||
      f->result.size != 32 || !cir_inline_type_ok(f->result, false) ||
      !cir_type_identical(f->result, f->params[0]) || !cir_type_identical(f->result, f->params[1]))
    return false;
  CirBlock *b = &f->blocks[0];
  if (b->len < 20 || b->len > CIR_INLINE_MAX_INSTS)
    return false;
  for (size_t j = 0; j < b->len; j++) {
    CirInst *i = &b->inst[j];
    CirId d = i->id, x = i->a, y = i->b;
    if (d >= f->next_id || x >= f->next_id || y >= f->next_id || (x && !seen[x]) ||
        (y && !seen[y]) || (d && seen[d]) ||
        i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))
      return false;
    if (d)
      seen[d] = 1;
    if (d && cir_sroa_const_int(i, val, known, &val[d])) {
      known[d] = 1;
      continue;
    }
    Home *a = h + x, *v = h + y;
    switch (i->op) {
    case CIR_PARAM:
      if (!d || i->imm > 1 || (param_mask & (1u << i->imm)) ||
          !cir_type_identical(i->type, f->params[i->imm]))
        return false;
      param_mask |= 1u << i->imm;
      prm[i->imm] = *i;
      h[d] = (Home){.base = d, .sz = 32, .p = {1 + 2 * i->imm, 2 + 2 * i->imm}};
      break;
    case CIR_LOCAL:
      if (!d || (i->imm != 16 && i->imm != 32) || i->type.kind != CIR_PTR || i->type.size != 8 ||
          i->hi > 64)
        return false;
      ptr = i->type;
      h[d] = (Home){.base = d, .sz = i->imm, .writable = 1};
      break;
    case CIR_CAST:
    case CIR_PTRADD: {
      if (!d || !a->base || (i->type.kind != CIR_PTR && i->type.kind != CIR_AGG))
        return false;
      uint64_t o = 0;
      if (i->op == CIR_PTRADD) {
        if (i->type.kind != CIR_PTR || !known[y])
          return false;
        o = val[y];
      }
      if (o > a->sz || (o % 16) || (i->type.kind == CIR_AGG && i->type.size > a->sz - o))
        return false;
      h[d] = (Home){.base = a->base, .off = a->off + o, .sz = a->sz - o};
      if (i->type.kind == CIR_AGG)
        h[d].sz = i->type.size;
      break;
    }
    case CIR_COPY: {
      unsigned z = i->type.size;
      if (d || i->type.kind != CIR_AGG || (z != 16 && z != 32) || !a->base || !v->base ||
          !h[a->base].writable || z > a->sz || z > v->sz)
        return false;
      uint8_t pieces[2] = {0};
      for (unsigned k = 0; k < z / 16; k++) {
        pieces[k] = h[v->base].p[v->off / 16 + k];
        if (!pieces[k])
          return false;
      }
      for (unsigned k = 0; k < z / 16; k++)
        h[a->base].p[a->off / 16 + k] = pieces[k];
      break;
    }
    case CIR_VECTOR_LANE:
      if (!d || nops == 2 || i->type.kind != CIR_AGG || i->type.size != 16 || a->sz < 16 ||
          v->sz < 16)
        return false;
      src[nops][0] = h[a->base].p[a->off / 16];
      src[nops][1] = h[v->base].p[v->off / 16];
      if (!src[nops][0] || src[nops][0] > 4 || !src[nops][1] || src[nops][1] > 4)
        return false;
      lanes[nops] = *i;
      h[d] = (Home){.base = d, .sz = 16, .p = {5 + nops, 0}};
      nops++;
      break;
    case CIR_RETURN:
      if (j + 1 != b->len || d || a->sz != 32 || a->off)
        return false;
      ret[0] = h[a->base].p[0];
      ret[1] = h[a->base].p[1];
      break;
    default:
      return false;
    }
  }
  if (nops != 2 || param_mask != 3 || !ptr.size || ret[0] < 5 || ret[0] > 6 || ret[1] < 5 ||
      ret[1] > 6 || ret[0] == ret[1])
    return false;
  /* Preserve operation order (including FP exceptions) even if the source
   * wrote the high half first. Use fresh private storage for the returned
   * bytes; copying out is intentionally left to the existing ABI lowering. */
  CirInst body[20];
  unsigned n = 0, id = 1;
  for (unsigned j = 0; j < 2; j++) {
    prm[j].id = id++;
    body[n++] = prm[j];
  }
  unsigned out = id++;
  body[n++] = (CirInst){
      .op = CIR_LOCAL, .id = out, .type = ptr, .imm = 32, .hi = f->result.align, .loc = f->loc};
  unsigned sixteen = id++;
  body[n++] = (CirInst){
      .op = CIR_CONST,
      .id = sixteen,
      .imm = 16,
      .loc = f->loc,
      .type = {.kind = CIR_INT, .bits = 64, .size = 8, .align = 8, .flags = CIR_UNSIGNED}};
  CirId input[4] = {1, 0, 2, 0}, dest[2] = {out, 0};
  for (unsigned j = 0; j < 2; j++) {
    input[2 * j + 1] = id++;
    body[n++] = (CirInst){.op = CIR_PTRADD,
                          .id = input[2 * j + 1],
                          .a = j + 1,
                          .b = sixteen,
                          .type = ptr,
                          .loc = f->loc};
  }
  dest[1] = id++;
  body[n++] = (CirInst){
      .op = CIR_PTRADD, .id = dest[1], .a = out, .b = sixteen, .type = ptr, .loc = f->loc};
  for (unsigned j = 0; j < 2; j++) {
    CirInst v = lanes[j];
    v.a = input[src[j][0] - 1];
    v.b = input[src[j][1] - 1];
    v.id = id++;
    body[n++] = v;
    body[n++] = (CirInst){.op = CIR_COPY,
                          .a = dest[ret[0] == 5 + j ? 0 : 1],
                          .b = v.id,
                          .type = {.kind = CIR_AGG, .size = 16, .align = 1},
                          .loc = v.loc};
  }
  body[n++] = (CirInst){.op = CIR_RETURN, .a = out, .loc = f->loc};
  memcpy(b->inst, body, n * sizeof(*body));
  b->len = n;
  f->next_id = id;
  return true;
}
