/* Bounded, straight-line store-rooted SLP; independent of loop widening,
 * scheduling and register allocation. Start with targets whose existing
 * V128_BIN_MEM lowers to real unaligned native SIMD, not scalar emulation. */
#include "air/slp.h"
#include "air/block_ir.h"
#include <limits.h>
#include <string.h>

enum { MAX_VALUES = 4096, MAX_BLOCKS = 128, WINDOW = 512, MAX_PACKS = 16 };
typedef struct {
  unsigned store, bin, ld[3], addr[3], width;
  unsigned ext[12], ne;
  AirOp op;
  int off[3];
} Lane;

static int word(const AirValue *v) {
  return air_int_width(v->type) == 64 && !air_is_float_type(v->type);
}
static int signed_small(uint64_t u, int64_t *n) {
  if (u <= (uint64_t)INT_MAX) {
    *n = (int64_t)u;
    return 1;
  }
  if (u >= 0u - (uint64_t)INT_MAX) {
    *n = -(int64_t)(0u - u);
    return 1;
  }
  return 0;
}
/* Fold a tiny full-word integer DAG for literal array indexes. Operations
 * are modulo 64 bits, exactly like AIR. No variable, load or host signed
 * overflow participates. */
static int literal(const AirFunction *f, unsigned id, unsigned depth,
                   uint64_t *z) {
  const AirValue *v = &f->v[id];
  if (depth > 4 || !word(v))
    return 0;
  if (v->op == AIR_IMM) {
    *z = v->imm;
    return 1;
  }
  if (v->op == AIR_SEXT || v->op == AIR_ZEXT) {
    if ((v->aux != 1 && v->aux != 2 && v->aux != 4) ||
        !literal(f, v->a, depth + 1, z))
      return 0;
    return air_fold_un(v->op, v->aux, *z, z);
  }
  if (v->op != AIR_ADD && v->op != AIR_SUB && v->op != AIR_MUL)
    return 0;
  uint64_t a, b;
  if (!literal(f, v->a, depth + 1, &a) || !literal(f, v->b, depth + 1, &b))
    return 0;
  *z = v->op == AIR_ADD ? a + b : v->op == AIR_SUB ? a - b : a * b;
  return 1;
}
/* Evaluate only proven constant displacements from a genuine frame base.
 * The bounded arithmetic stays in int64_t even for hostile constants. */
static int frame_off(const AirFunction *f, unsigned id, unsigned depth,
                     int64_t *off) {
  const AirValue *v = &f->v[id];
  if (!word(v) || depth > 5)
    return 0;
  if (v->op == AIR_FRAME_ADDR)
    return signed_small(v->imm, off);
  if (v->op == AIR_COPY)
    return frame_off(f, v->a, depth + 1, off);
  if (v->op != AIR_ADD && v->op != AIR_SUB)
    return 0;
  unsigned a = v->a, b = v->b;
  uint64_t raw;
  if (!literal(f, b, 0, &raw)) {
    if (v->op != AIR_ADD || !literal(f, a, 0, &raw))
      return 0;
    a = b;
  }
  int64_t k;
  if (!signed_small(raw, &k) || !frame_off(f, a, depth + 1, off))
    return 0;
  *off += v->op == AIR_ADD ? k : -k;
  return 1;
}
static int extension(const AirValue *v) {
  return v->op == AIR_SEXT || v->op == AIR_ZEXT;
}
static void use(uint8_t *u, unsigned id) {
  if (u[id] < 2)
    u[id]++;
}

/* Leaf only. Prove no frame address ever reaches a return, stored data,
 * a call, assembly or an unmodelled operation. Variables are conservative:
 * a frame address stored in one is an escape, not a local noalias promise. */
static int private_uses(const AirFunction *f, uint8_t *uses) {
  uint8_t ptr[MAX_VALUES] = {0};
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    int n = air_arity(v->op);
    if (n < 0 || v->op == AIR_CALL || v->op == AIR_RAW_ASM ||
        v->op == AIR_STACK_ALLOC || v->op == AIR_STACK_RESTORE ||
        v->op == AIR_STACK_SAVE || v->op == AIR_BOUNDS_CHECK ||
        v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS ||
        v->op == AIR_BITOP || v->op == AIR_X64_ATOMIC_LOAD ||
        v->op == AIR_X64_ATOMIC_EXCHANGE)
      return 0;
    unsigned operands[3] = {v->a, v->b, v->c}, mask = 0;
    for (int j = 0; j < n; j++) {
      unsigned id = operands[j];
      /* Defer these pure unary edges until we know whether the extension
       * itself is live. CIR low-bit lowering can leave dead wrappers over
       * loads which otherwise have just one (packable) use. */
      if (!extension(v))
        use(uses, id);
      if (ptr[id])
        mask |= 1u << j;
    }
    if (v->op == AIR_FRAME_ADDR) {
      ptr[i] = 1;
      continue;
    }
    if (!mask)
      continue;
    switch (v->op) {
    case AIR_COPY:
    case AIR_ADD:
    case AIR_SUB:
      ptr[i] = 1;
      break;
    case AIR_LOAD:
      break;
    case AIR_STORE:
      if (mask & 2u)
        return 0;
      ptr[i] = 1;
      break; /* conservatively taint unused result */
    case AIR_MEMCPY_SMALL:
    case AIR_MEMSET_SMALL:
      ptr[i] = (mask & 1u) != 0;
      break;
    case AIR_MEMCMP_SMALL:
      break;
    default:
      return 0;
    }
  }
  for (unsigned k = 0; k < f->nb; k++)
    if (air_exit_has_value(f->block[k].exit)) {
      unsigned id = f->block[k].result;
      use(uses, id);
      if (ptr[id])
        return 0;
    }
  /* Value operands precede their users. Walk just extension edges in
   * reverse order, keeping any wrapper reached through another live
   * wrapper, a block result, or a non-extension instruction. */
  for (unsigned i = f->nv; i--;) {
    const AirValue *v = &f->v[i];
    if (extension(v) && uses[i])
      use(uses, v->a);
  }
  return 1;
}
static int lane(const AirFunction *f, const uint8_t *uses, unsigned id, Lane *p,
                int arith) {
  const AirValue *st = &f->v[id];
  if (st->op != AIR_STORE || uses[id] ||
      (st->aux != 1 && st->aux != 2 && st->aux != 4 && st->aux != 8))
    return 0;
  unsigned w = (unsigned)st->aux;
  *p = (Lane){.store = id, .bin = st->b, .addr = {st->a}, .width = w};
  /* A widening or explicit frontend truncation to at least W bytes cannot
   * change the low W bytes of bitwise or modular lane arithmetic. Every removed
   * wrapper is single-use.
   */
  for (unsigned j = 0; j < 3; j++) {
    unsigned *idp = j ? &p->ld[j - 1] : &p->bin;
    const AirValue *v = &f->v[*idp];
    unsigned depth = 0;
    while (v->op == AIR_ZEXT || v->op == AIR_SEXT) {
      if (++depth > 4)
        return 0;
      if (uses[*idp] != 1 || (v->aux != 1 && v->aux != 2 && v->aux != 4) ||
          (unsigned)v->aux < w || air_int_width(v->type) < w * 8)
        return 0;
      p->ext[p->ne++] = *idp;
      *idp = v->a;
      v = &f->v[*idp];
    }
    if (!j) {
      /* Narrow C operands may have promoted to signed int. Their high
       * intermediate bits are dead, and addition/subtraction modulo the
       * store width is independent of extension. For 32/64 bits require
       * an unsigned AIR result; do not speculate on signed overflow. */
      int wrapping = arith && (v->op == AIR_ADD || v->op == AIR_SUB) &&
                     (w < 4 || !air_int_signed(v->type));
      if (uses[*idp] != 1 ||
          (!wrapping && v->op != AIR_AND && v->op != AIR_OR &&
           v->op != AIR_XOR) ||
          air_int_width(v->type) < w * 8)
        return 0;
      p->op = v->op;
      p->ld[0] = v->a;
      p->ld[1] = v->b;
      continue;
    }
    if (v->op != AIR_LOAD || (v->aux != (int)w && v->aux != (int)(w | 16)) ||
        uses[*idp] != 1 || air_int_width(v->type) < w * 8 ||
        air_is_float_type(v->type))
      return 0;
    p->addr[j] = v->a;
  }
  for (unsigned j = 0; j < 3; j++) {
    int64_t x;
    if (!frame_off(f, p->addr[j], 0, &x) || x < -(int64_t)f->frame_size ||
        x > -(int64_t)w)
      return 0;
    p->off[j] = (int)x;
  }
  return 1;
}
/* Single-use scalar a*b+dst: the third load is a true addend read
 * from exactly the eventual store slot. This means the resulting store
 * can name all memory accesses explicitly with three address operands. */
static int fma_lane(const AirFunction *f,const uint8_t *uses,unsigned id,Lane *p) {
  const AirValue *st=&f->v[id];
  if(st->op!=AIR_STORE||uses[id]||(st->aux!=(32|4)&&st->aux!=(32|8)))return 0;
  unsigned w=(unsigned)st->aux&15u;
  const AirValue *fma=&f->v[st->b];
  AirType ty=w==4?AIR_F32:AIR_F64;
  if(fma->op!=AIR_FMA||fma->type!=ty||uses[st->b]!=1)return 0;
  *p=(Lane){.store=id,.bin=st->b,.ld={fma->a,fma->b,fma->c},
            .addr={st->a},.width=w,.op=AIR_FMA};
  for(unsigned j=0;j<3;j++){
    const AirValue *ld=&f->v[p->ld[j]];
    if(ld->op!=AIR_LOAD||ld->type!=ty||uses[p->ld[j]]!=1||
       ld->aux!=(int)(w|32))return 0;
    int64_t x;
    if(!frame_off(f,ld->a,0,&x)||x<-(int64_t)f->frame_size||x>-(int64_t)w)
      return 0;
    if(j==2){
      int64_t dst;
      if(!frame_off(f,st->a,0,&dst)||dst!=x)return 0;
      p->off[0]=(int)dst;
    }else{
      p->addr[j+1]=ld->a;
      p->off[j+1]=(int)x;
    }
  }
  return 1;
}
static unsigned pack(AirFunction *f,const uint8_t *uses,const AirBlock *b,
                     unsigned id,int arith,int fma_ok,unsigned win_lim) {
  Lane v[16];
  int fused=fma_ok&&fma_lane(f,uses,id,&v[0]);
  if(!fused&&!lane(f,uses,id,&v[0],arith))
    return 0;
  unsigned n = 16 / v[0].width, got = 1, lo = id, hi = id;
  for (unsigned i = id + 1; got < n && i < b->end && i - id < win_lim; i++) {
    if (f->v[i].op != AIR_STORE)
      continue;
    Lane *p = &v[got];
    if (!(fused?fma_lane(f,uses,i,p):lane(f,uses,i,p,arith)) || p->op != v[0].op ||
        p->width != v[0].width)
      return 0;
    int64_t delta = (int64_t)got * p->width;
    if (p->off[0] != (int64_t)v[0].off[0] + delta)
      return 0;
    int normal = p->off[1] == (int64_t)v[0].off[1] + delta &&
                 p->off[2] == (int64_t)v[0].off[2] + delta;
    int swapped = p->off[2] == (int64_t)v[0].off[1] + delta &&
                  p->off[1] == (int64_t)v[0].off[2] + delta;
    if (!normal && (!swapped || fused || p->op == AIR_SUB))
      return 0;
    ++got;
    hi = i;
  }
  if (got != n)
    return 0;
  for (unsigned j = 0; j < n; j++)
    for (unsigned k = 0; k < (fused?3u:2u); k++)
      if (v[j].ld[k] < lo)
        lo = v[j].ld[k];
  if (lo < b->start || hi - lo >= win_lim)
    return 0;
  /* Disallow all cross-lane read-after-write dependences. Equal bases are
   * lane-wise in-place and safe. Two read-only sources may overlap. */
  for (unsigned k = 1; k < 3; k++) {
    int64_t gap = (int64_t)v[0].off[0] - v[0].off[k];
    if ((gap || fused) && gap > -16 && gap < 16)
      return 0;
  }
  uint8_t member[WINDOW] = {0};
  for (unsigned k = 0; k < n; k++) {
    member[v[k].store - lo] = member[v[k].bin - lo] = 1;
    for (unsigned j = 0; j < v[k].ne; j++)
      member[v[k].ext[j] - lo] = 1;
    member[v[k].ld[0] - lo] = member[v[k].ld[1] - lo] = 1;
    if(fused)member[v[k].ld[2] - lo]=1;
  }
  for (unsigned i = lo; i <= hi; i++)
    if (!member[i - lo]) {
      const AirValue *node = &f->v[i];
      switch (node->op) {
      case AIR_NOP:
      case AIR_IMM:
      case AIR_FRAME_ADDR:
      case AIR_COPY:
      case AIR_ADD:
      case AIR_SUB:
      case AIR_MUL:
      case AIR_AND:
      case AIR_OR:
      case AIR_XOR:
      case AIR_ZEXT:
      case AIR_SEXT:
        break;
      default:
        return 0; /* memory, trap, control, or side effect */
      }
    }
  int line = f->v[hi].line;
  for (unsigned i = lo; i <= hi; i++)
    if (member[i - lo])
      f->v[i] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
  f->v[hi] = (AirValue){.op = AIR_V128_BIN_MEM,
                        .type = AIR_U64,
                        .line = line,
                        .a = v[0].addr[0],
                        .b = v[0].addr[1],
                        .c = v[0].addr[2],
                        .aux = v[0].op == AIR_AND  ? AIR_VEC_AND
                               : v[0].op == AIR_OR ? AIR_VEC_OR
                                                   : AIR_VEC_XOR};
  if(fused){
    f->v[hi].op=AIR_V128_FMA_ACCUM_MEM;
    f->v[hi].aux=(int)v[0].width;
  } else if (v[0].op == AIR_ADD || v[0].op == AIR_SUB) {
    f->v[hi].op = AIR_V128_LANE_MEM;
    f->v[hi].aux = v[0].op == AIR_ADD ? AIR_LANE_ADD : AIR_LANE_SUB;
    f->v[hi].imm = v[0].width;
  }
  return hi + 1;
}
unsigned air_slp_pack_frame_ex(AirTarget target, AirFunction *f, unsigned cert,
                               const AirSlpFrameCaps *caps) {
  unsigned max_packs = (caps && caps->max_packs) ? caps->max_packs : MAX_PACKS;
  unsigned win_lim = (caps && caps->window && caps->window < WINDOW)
                         ? caps->window : WINDOW;
  unsigned max_vals = (caps && caps->max_values && caps->max_values < MAX_VALUES)
                          ? caps->max_values : MAX_VALUES;
  int is_wasm = (target == AIR_TARGET_WASM64 || target == AIR_TARGET_WASM32);
  if (!(cert & AIR_SLP_PLAIN_FRAME) ||
      (cert & ~(AIR_SLP_PLAIN_FRAME | AIR_SLP_LANE_ARITH | AIR_SLP_FMA_NONTRAPPING)) || !f ||
      (target != AIR_TARGET_X64_SYSV && target != AIR_TARGET_X64_WIN64 &&
       target != AIR_TARGET_AARCH64 && !is_wasm) ||
      (is_wasm && !(f->target_features & AIR_FEATURE_SIMD128)) ||
      !f->v || !f->block || f->argc > 128 || f->nswitches || f->nswitch_cases ||
      !f->nv || f->nv > max_vals || !f->nb || f->nb > MAX_BLOCKS ||
      f->frame_size < 16 ||
      ((target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64) &&
       f->x64_no_sse) || f->x64_gnu_setjmp ||
      f->has_setjmp || f->npins || f->ncalls || f->nasms || f->bc_fail_fn ||
      f->is_vararg || f->x64_debug || f->x64_cfi ||
      f->cir_hazard_certs || !air_valid(f))
    return 0;
  uint8_t uses[MAX_VALUES] = {0};
  if (!private_uses(f, uses))
    return 0;
  /* Shared lane arithmetic lowering is supported on x86-64 SSE2, AArch64 NEON, and Wasm SIMD128. */
  int arith = (cert & AIR_SLP_LANE_ARITH) != 0;
  int fma_ok = (cert & AIR_SLP_FMA_NONTRAPPING) &&
               ((target == AIR_TARGET_X64_SYSV &&
                 ((f->target_features & AIR_FEATURE_X64_FMA3_AOT) ||
                  (!f->is_aot && (f->target_features & AIR_FEATURE_FMA3)))) ||
                (is_wasm && (f->target_features & AIR_FEATURE_RELAXED_SIMD)));
  unsigned packs = 0;
  for (unsigned k = 0; k < f->nb && packs < max_packs; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && packs < max_packs; i++)
      if (f->v[i].op == AIR_STORE) {
        unsigned next = pack(f, uses, b, i, arith, fma_ok, win_lim);
        if (next) {
          ++packs;
          i = next - 1;
        }
      }
  }
  /* Remove an orphaned pure wrapper only when its input was erased by a
   * committed pack. Forward order also detaches chains of such wrappers.
   * No-pack and genuinely shared (including exit-live) inputs stay intact. */
  if (packs) {
    for (unsigned i = 0; i < f->nv; i++) {
      AirValue *v = &f->v[i];
      if (!uses[i] && extension(v) && f->v[v->a].op == AIR_NOP)
        *v = (AirValue){.op = AIR_NOP, .type = AIR_U64};
    }
  }
  return packs;
}

unsigned air_slp_pack_frame(AirTarget target, AirFunction *f, unsigned cert) {
  return air_slp_pack_frame_ex(target, f, cert, NULL);
}
