/* Included only by the native paired HolyC frontend. This is data for the
 * compiler's link pass, not executable host code or legacy loader metadata. */
enum { HCRT_IR_BODIES = 256, HCRT_IR_VALUES = 192, HCRT_IR_BLOCKS = 24,
       HCRT_IR_ARGS = 6, HCRT_IR_FUEL = 1024 };
typedef struct HcrtVmLink HcrtVmLink;
static void hcrt_vm_link_free(HcrtVmLink *);

typedef struct {
  HcCHashFun *symbol;
  uintptr_t rip;
  char name[AIR_AOT_NAME];
  AirBytecodeBuffer wire;
  unsigned used;
} HcrtIrBody;
struct HcrtIrSet {
  unsigned n;
  HcrtVmLink *link;
  HcrtIrBody body[HCRT_IR_BODIES];
  HcrtIrBody selected;  /* An explicit export is independent of the fold budget. */
};
static _Thread_local AirBytecodeBuffer hcrt_export;

static int hcrt_word(AirType t) { return t == AIR_I64 || t == AIR_U64; }

/* Native lowering also materializes private word-sized stack homes. Admit
 * only exact aligned, non-overlapping offsets used as LOAD/STORE addresses:
 * no escaping address, indirect memory, volatile access, or byte access.
 * The VM must see the same initialization as native code: unset slots trap
 * instead of supplying an invented initial value. Never change native IR. */
enum { HCRT_IR_HOMES = 24 };
typedef struct {
  AirFunction f;
  AirValue values[HCRT_IR_VALUES];
  AirVar vars[HCRT_IR_VALUES+HCRT_IR_HOMES];
} HcrtIrScalarView;

static int hcrt_ir_project_view(const AirFunction *f,HcrtIrScalarView *out) {
  AirFunction view = *f;
  AirValue *val=out->values;
  AirVar *vars=out->vars;
  int64_t offsets[HCRT_IR_HOMES];
  unsigned n = 0;
  if (!air_valid(f)) return 0;
  if (f->nv) memcpy(val, f->v, f->nv * sizeof *val);
  if (f->nvars) memcpy(vars, f->vars, f->nvars * sizeof *vars);
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_FRAME_ADDR) {
      if (v->aux) return 0;
      val[i] = (AirValue){.op=AIR_NOP, .type=AIR_I64};
      continue;
    }
    int mem = v->op == AIR_LOAD || v->op == AIR_STORE;
    if (mem) {
      const AirValue *base = &f->v[v->a];
      int64_t off = (int64_t)base->imm;
      int store = v->op == AIR_STORE;
      AirType t = store ? f->v[v->b].type : v->type;
      if (base->op != AIR_FRAME_ADDR || (off & 7) || !hcrt_word(t) ||
          !(v->aux == 8 || (!store && v->aux == 24)) || v->imm ||
          !((off >= -(int64_t)f->frame_size && off <= -8) ||
            (off >= 16 && off <= f->neg_span))) return 0;
      unsigned j = 0;
      while (j < n && offsets[j] != off) ++j;
      if (j == n) {
        if (n == HCRT_IR_HOMES) return 0;
        offsets[n++] = off;
        vars[f->nvars + j] = (AirVar){.type=t};
      } else if (vars[f->nvars + j].type != t) return 0;
      val[i] = (AirValue){.op=store ? AIR_VSET : AIR_VGET, .type=t,
                          .a=store ? v->b : 0, .imm=f->nvars + j};
    }
    int arity = air_arity(v->op);
    if ((arity > 0 && !mem && f->v[v->a].op == AIR_FRAME_ADDR) ||
        (arity > 1 && f->v[v->b].op == AIR_FRAME_ADDR) ||
        (arity > 2 && f->v[v->c].op == AIR_FRAME_ADDR)) return 0;
  }
  for (unsigned k=0; k<f->nb; ++k)
    if (air_exit_has_value(f->block[k].exit) &&
        f->v[f->block[k].result].op == AIR_FRAME_ADDR) return 0;
  view.v = val; view.vars = vars; view.nvars += n;
  view.frame_size = view.neg_span = 0; view.skip_verify = 0;
  out->f=view;
  return 1;
}

static int hcrt_ir_scalar_candidate(const AirFunction *f) {
  if (f->argc > HCRT_IR_ARGS || !f->nb || f->nb > HCRT_IR_BLOCKS ||
      f->nv > HCRT_IR_VALUES || f->nvars > HCRT_IR_VALUES || f->bc_fail_fn ||
      f->npins || f->nasms || f->ncalls || f->ncall_args || f->is_vararg ||
      f->param_stack || f->ret_f64 || f->sysv_ret_abi || f->has_setjmp ||
      f->extra_frame || f->x64_gnu_setjmp) return 0;
  for (unsigned i = 0; i < f->argc; i++)
    if (f->param_f64 && f->param_f64[i]) return 0;
  return 1;
}

/* Adapt trusted, owned AIR into the VM's in-memory scalar subset. Arguments
 * and private frame homes are the only inputs; no AIRBC encoding or decoding. */
static int hcrt_ir_evaluate_retained(const AirFunction *f,const uint64_t *args,
                                      unsigned argc,uint64_t *result) {
  if (!hcrt_ir_scalar_candidate(f)) return 0;
  AirFunction view=*f;
  view.frame_size=view.neg_span=0;
  view.skip_verify=0;
  AirInterpretStatus status=air_interpret_scalar(&view,args,argc,HCRT_IR_FUEL,result);
  if (status==AIR_INTERPRET_OK) return 1;
  if (status!=AIR_INTERPRET_UNSUPPORTED) return 0;
  HcrtIrScalarView projected;
  return hcrt_ir_project_view(f,&projected) &&
         air_interpret_scalar(&projected.f,args,argc,HCRT_IR_FUEL,result)==AIR_INTERPRET_OK;
}

/* Optional shared-global projection (AIWN_HCRT_AIRBC_SHARED=1). Absolute
 * symbol accesses become private guest offsets so several VM threads can share
 * one address space, while ordinary frame homes become slots exactly like the
 * scalar projection. Symbol S lives at HCRT_SHARED_BASE + S*HCRT_SHARED_STRIDE
 * + addend, identical across every function of one image. */
enum { HCRT_SHARED_BASE = 8, HCRT_SHARED_STRIDE = 8 };
static int hcrt_shared_selected;
#define HCRT_SHARED_REJECT(at, why) do { \
    if (hcrt_shared_selected && getenv("AIWN_BLOCK_TRACE")) \
      fprintf(stderr, "HCRT shared: reject %s at value %d (nv=%u)\n", (why), (int)(at), f->nv); \
    return 0; } while (0)
static int hcrt_ir_shared_encode(const AirFunction *f, AirBytecodeBuffer *wire) {
  if (!getenv("AIWN_HCRT_AIRBC_SHARED")) return 0;
  if (!air_valid(f)) HCRT_SHARED_REJECT(-1, "invalid AIR");
  if (f->nv > HCRT_IR_VALUES || f->nvars > HCRT_IR_VALUES) HCRT_SHARED_REJECT(-1, "too many values");
  if (f->ncalls || f->nasms || f->npins || f->is_vararg || f->param_stack ||
      f->sysv_ret_abi || f->ret_f64) HCRT_SHARED_REJECT(-1, "function metadata");
  AirValue vals[HCRT_IR_VALUES];
  AirVar vars[HCRT_IR_VALUES + HCRT_IR_HOMES];
  int64_t homes[HCRT_IR_HOMES];
  unsigned nhomes = 0, nvars = f->nvars;
  uint64_t max_sym = 0;
  int any_global = 0;
  if (f->nv) memcpy(vals, f->v, f->nv * sizeof *vals);
  if (f->nvars) memcpy(vars, f->vars, f->nvars * sizeof *vars);
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *orig = &f->v[i];
    AirValue *v = &vals[i];
    if (orig->op == AIR_FRAME_ADDR) {
      if (orig->aux) HCRT_SHARED_REJECT(i, "frame address aux");
      *v = (AirValue){.op=AIR_NOP, .type=AIR_I64};
      continue;
    }
    if (orig->op == AIR_DATA_ADDR || orig->op == AIR_SHORT_ADDR ||
        orig->op == AIR_X64_ABS_ADDR32) {
      /* Absolute symbol accesses become guest offsets in every context:
       * direct values, indirect pointer slots and call-free address math. */
      if (orig->aux < 0) HCRT_SHARED_REJECT(i, "negative symbol id");
      if ((uint64_t)orig->aux > max_sym) max_sym = (uint64_t)orig->aux;
      *v = (AirValue){.op=AIR_IMM, .type=orig->type,
                      .imm=HCRT_SHARED_BASE + (uint64_t)orig->aux * HCRT_SHARED_STRIDE + orig->imm};
      any_global = 1;
      continue;
    }
    int mem = orig->op == AIR_LOAD || orig->op == AIR_STORE;
    if (mem) {
      if (air_mem_is_volatile(orig) || air_mem_has_unknown_mode(orig))
        HCRT_SHARED_REJECT(i, "volatile or unknown memory mode");
      /* Profile 2 words are U64 and loads zero-extend. A 64-bit signed load
       * is bit-identical, so drop the signed marker; narrower signed loads
       * keep the gap. */
      if (orig->op == AIR_LOAD && (orig->aux & 15) == 8 && (orig->aux & 16))
        vals[i].aux = 8;
      vals[i].type = AIR_U64;
      const AirValue *base = &f->v[orig->a];
      int store = orig->op == AIR_STORE;
      if (base->op == AIR_FRAME_ADDR) {
        int64_t off = (int64_t)base->imm;
        AirType t = store ? f->v[orig->b].type : orig->type;
        if ((off & 7) || !hcrt_word(t) ||
            !(orig->aux == 8 || (!store && orig->aux == 24)) || orig->imm ||
            !((off >= -(int64_t)f->frame_size && off <= -8) ||
              (off >= 16 && off <= f->neg_span)))
          HCRT_SHARED_REJECT(i, "invalid frame home");
        unsigned j = 0;
        while (j < nhomes && homes[j] != off) ++j;
        if (j == nhomes) {
          if (nhomes == HCRT_IR_HOMES) HCRT_SHARED_REJECT(i, "too many homes");
          homes[nhomes++] = off;
          vars[nvars + j] = (AirVar){.type=t};
        } else if (vars[nvars + j].type != t) HCRT_SHARED_REJECT(i, "home type mismatch");
        *v = (AirValue){.op=store?AIR_VSET:AIR_VGET, .type=t,
                        .a=store?orig->b:0, .imm=nvars + j};
      } else if (base->op == AIR_ADD &&
                 (f->v[base->a].op == AIR_FRAME_ADDR ||
                  f->v[base->b].op == AIR_FRAME_ADDR)) {
        HCRT_SHARED_REJECT(i, "frame address arithmetic is not projected");
      }
    }
    int arity = air_arity(orig->op);
    if ((arity > 0 && !mem && f->v[orig->a].op == AIR_FRAME_ADDR) ||
        (arity > 1 && f->v[orig->b].op == AIR_FRAME_ADDR) ||
        (arity > 2 && f->v[orig->c].op == AIR_FRAME_ADDR))
      HCRT_SHARED_REJECT(i, "frame address escapes");
  }
  for (unsigned k = 0; k < f->nb; ++k)
    if (air_exit_has_value(f->block[k].exit) &&
        f->v[f->block[k].result].op == AIR_FRAME_ADDR)
      HCRT_SHARED_REJECT(k, "block result is a frame address");
  if (!any_global) HCRT_SHARED_REJECT(-1, "no global access");
  size_t window = HCRT_SHARED_BASE + (size_t)(max_sym + 1) * HCRT_SHARED_STRIDE;
  if (window > AIR_BYTECODE_MAX_GUEST_BYTES) HCRT_SHARED_REJECT(-1, "guest window too large");
  AirFunction view = *f;
  view.v = vals;
  view.vars = vars;
  view.nvars = nvars + nhomes;
  view.frame_size = view.neg_span = 0;
  view.extra_frame = 0;
  view.skip_verify = 0;
  AirBytecodeError berr = {0};
  AirBytecodeStatus es = air_bytecode_encode_memory(&view, window, wire, &berr);
  if (es != AIR_BYTECODE_OK) {
    if (hcrt_shared_selected && getenv("AIWN_BLOCK_TRACE"))
      fprintf(stderr, "HCRT shared: encode_memory status %d window %zu: %s\n",
              (int)es, window, berr.message ? berr.message : "?");
    return 0;
  }
  return 1;
}

static int hcrt_ir_encode(const AirFunction *f, AirBytecodeBuffer *wire) {
  if (hcrt_ir_shared_encode(f, wire)) return 1;
  if (!hcrt_ir_scalar_candidate(f)) return 0;
  /* Scalar profile 1 rejects all memory, addresses, calls and raw operations,
   * even in untaken blocks. Consequently the unused native stack reservation
   * isn't a semantic input. Keep all blocks, slots and argument numbering. */
  AirFunction view = *f;
  view.frame_size = view.neg_span = 0;
  view.skip_verify = 0;
  if (air_bytecode_encode(&view, wire, NULL) == AIR_BYTECODE_OK) return 1;

  /* A small pure function may still use the standard frontend's argument
   * homes. Reuse its checked extraction rather than interpreting native
   * pointers or erasing arbitrary LOADs. Profile 1 still excludes ref reads. */
  HcrtIrScalarView projected;
  if (hcrt_ir_project_view(f,&projected) &&
      air_bytecode_encode(&projected.f,wire,NULL)==AIR_BYTECODE_OK) return 1;
  AirInlineLeaf leaf;
  view = *f;
  view.skip_verify = 0;
  if (!air_inline_extract(&view, &leaf)) return 0;
  AirBlock b = {.start=0, .end=leaf.n, .exit=AIR_RET, .result=leaf.result};
  view = (AirFunction){.v=leaf.value, .nv=leaf.n, .block=&b, .nb=1, .argc=leaf.argc};
  return air_bytecode_encode(&view, wire, NULL) == AIR_BYTECODE_OK;
}

static void hcrt_ir_remember(AirAotModule *m, HcCHashFun *fun, uintptr_t rip,
                             const AirFunction *f) {
  const char *name = (const char *)fun->base.base.base.str;
  const char *pick = getenv("AIWN_HCRT_AIRBC_SYMBOL");
  if (!name || !*name || strlen(name) >= AIR_AOT_NAME ||
      air_aot_local_fun(m->table, name) != fun) return;
  int selected = pick && !strcmp(pick, name);
  HcrtIrSet *ir = m->ir;
  if (!selected && ir->n == HCRT_IR_BODIES) return;
  AirBytecodeBuffer wire = {0};
  hcrt_shared_selected = selected;
  if (!hcrt_ir_encode(f, &wire)) {
    hcrt_shared_selected = 0;
    if (selected && getenv("AIWN_BLOCK_TRACE")) {
      fprintf(stderr, "HCRT AIRBC: '%s' outside scalar profile (%u blocks, %u values, %u pins).\n",
              name, f->nb, f->nv, f->npins);
    }
    return;
  }
  hcrt_shared_selected = 0;
  HcrtIrBody *e;
  if (ir->n < HCRT_IR_BODIES) e = &ir->body[ir->n++];
  else {
    /* Keep last definition for explicit export, outside the fold budget. */
    air_bytecode_buffer_dispose(&ir->selected.wire);
    e = &ir->selected;
  }
  *e = (HcrtIrBody){.symbol=fun, .rip=rip, .wire=wire};
  strcpy(e->name, name);
}

static HcrtIrBody *hcrt_ir_lookup(HcrtIrSet *ir, HcCHashFun *fun, uintptr_t rip) {
  for (unsigned i = ir->n; i--;) {
    HcrtIrBody *e = &ir->body[i];
    if (e->symbol == fun && e->rip == rip) return e;
  }
  return NULL;
}

static int hcrt_ir_args(const AirFunction *caller, unsigned block, unsigned at,
                        uint64_t args[HCRT_IR_ARGS], unsigned *argc) {
  if (block >= caller->nb || at < caller->block[block].start ||
      at >= caller->block[block].end || at >= caller->nv) return 0;
  const AirValue *v = &caller->v[at];
  if (v->op != AIR_CALL || !hcrt_word(v->type) || (unsigned)v->aux >= caller->ncalls) return 0;
  const AirCall *c = &caller->calls[v->aux];
  if (!c->is_short || c->ret_f64 || c->sysv_ret_abi || c->is_vararg ||
      c->x64_ms_abi || c->x64_tls_gd || c->has_vargc_val ||
      c->nargs > HCRT_IR_ARGS || c->arg_start > caller->ncall_args ||
      c->nargs > caller->ncall_args - c->arg_start) return 0;
  for (unsigned i = 0; i < c->nargs; ++i) {
    const AirCallArg *a = &caller->call_args[c->arg_start + i];
    if (a->is_f64 || a->on_stack.size || a->val < caller->block[block].start ||
        a->val >= at || !hcrt_word(caller->v[a->val].type)) return 0;
    if (!args) continue; /* Check native word ABI without requiring constants. */
    const AirValue *arg = &caller->v[a->val];
    /* AIR_ZERO is the unary logical-not operation, not a literal.
     * Its operand may be dynamic. Only an immediate is proven here. */
    if (arg->op != AIR_IMM) return 0;
    args[i] = arg->imm;
  }
  *argc = c->nargs;
  return 1;
}

static int hcrt_ir_fold_body(HcrtIrBody *e, AirFunction *caller,
                             unsigned block, unsigned at) {
  uint64_t args[HCRT_IR_ARGS];
  unsigned argc;
  if (!e || !e->wire.bytes || !hcrt_ir_args(caller, block, at, args, &argc)) return 0;
  AirValue *v = &caller->v[at];
  AirBytecodeProgram *p = air_bytecode_decode(e->wire.bytes, e->wire.size, NULL);
  if (!p) return 0;
  uint64_t result;
  AirInterpretStatus s = air_interpret_scalar(air_bytecode_function(p), args, argc,
                                              HCRT_IR_FUEL, &result);
  air_bytecode_program_free(p);
  /* Trap, uninitialized slot, signature mismatch, or exhausted fuel: leave
   * the call untouched and allow the ordinary inliner its normal chance. */
  if (s != AIR_INTERPRET_OK) return 0;
  *v = (AirValue){.op=AIR_IMM, .imm=result, .type=v->type, .line=v->line,
                  .debug_location=v->debug_location};
  e->used = 1;
  return 1;
}

static int hcrt_ir_fold(AirAotModule *m, HcCHashFun *fun, uintptr_t rip,
                        AirFunction *caller, unsigned block, unsigned at) {
  return hcrt_ir_fold_body(hcrt_ir_lookup(m->ir, fun, rip),caller,block,at);
}

static int hcrt_ir_finish(AirAotModule *m, int valid) {
  HcrtIrSet *ir = m->ir;
  const char *pick = getenv("AIWN_HCRT_AIRBC_SYMBOL");
  HcrtIrBody *save = NULL;
  air_bytecode_buffer_dispose(&hcrt_export);
  for (unsigned i=0; valid && i <= ir->n; ++i) {
    HcrtIrBody *e = i < ir->n ? &ir->body[i] : &ir->selected;
    if (!e->wire.bytes || (!e->used && (!pick || strcmp(pick,e->name)))) continue;
    HcCHashFun *final = air_aot_local_fun(m->table, e->name);
    if (!final || final != e->symbol || (uintptr_t)final->exe_addr != e->rip) {
      if (e->used) {
        HcrtIrBody *replacement = final ? hcrt_ir_lookup(ir, final, (uintptr_t)final->exe_addr) : NULL;
        valid = replacement && replacement->wire.size == e->wire.size &&
                !memcmp(replacement->wire.bytes, e->wire.bytes, e->wire.size);
      }
      continue;
    }
    if (pick && !strcmp(pick,e->name)) save = e;
  }
  if (valid && save) {
    hcrt_export = save->wire;
    save->wire = (AirBytecodeBuffer){0};
  }
  for (unsigned i=0; i < ir->n; ++i) air_bytecode_buffer_dispose(&ir->body[i].wire);
  air_bytecode_buffer_dispose(&ir->selected.wire);
  hcrt_vm_link_free(ir->link);
  free(ir);
  return valid;
}

/* Called only on successful -b/-db exit. The AIRBC has no host pointers
 * and is never read back into a native compilation from disk. */
int AiwnHcrtAirbcSave(void) {
  const char *path = getenv("AIWN_HCRT_AIRBC_OUT");
  const char *sym = getenv("AIWN_HCRT_AIRBC_SYMBOL");
  if (!path && !sym) return 1;
  if (!path || !*path || !sym || !*sym || !hcrt_export.bytes) {
    fprintf(stderr, "HCRT AIRBC: no retained scalar body or missing export path/name.\n");
    return 0;
  }
  FILE *fp = fopen(path, "wbx");
  if (!fp) { perror("HCRT AIRBC create"); return 0; }
  int ok = fwrite(hcrt_export.bytes, 1, hcrt_export.size, fp) == hcrt_export.size;
  if (fclose(fp)) ok = 0;
  if (!ok) { remove(path); fputs("HCRT AIRBC write failed\n", stderr); }
  air_bytecode_buffer_dispose(&hcrt_export);
  return ok;
}
