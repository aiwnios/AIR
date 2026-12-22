/* A residual read, not a fold of any bytes in the original global image.
 * Only one ordinary aligned word of an exported image array is admitted. */
typedef struct {
  HcCHashFun *fun;
  const HcCHash *global;
  uintptr_t rip;
  size_t size;
  int64_t global_rip;
  unsigned unit, slot;
  HcrtNativeData data;
} HcrtStockRead;

static const HcCHashGlblVar *hcrt_stock_array(const HcCHash *h) {
  enum { GV_ARRAY=32 };
  if (!h || (h->type&(HC_HTT_GLBL_VAR|UNIT_EXPORT))!=(HC_HTT_GLBL_VAR|UNIT_EXPORT) ||
      (h->type&~(HC_HTT_GLBL_VAR|UNIT_EXPORT|UNIT_PUBLIC))) return NULL;
  const HcCHashGlblVar *g=(const HcCHashGlblVar *)h;
  if (g->flags!=GV_ARRAY || g->base.import_name || g->base.import_nameim ||
      g->fun_ptr || !g->dim.next || g->dim.next->next ||
      !hcrt_unit_word(g->var_class) ||
      g->size<8 || (g->size&7) || g->dim.total_cnt!=g->size/8 ||
      g->dim.next->cnt!=g->dim.total_cnt ||
      g->data_addr_rip<0 || (g->data_addr_rip&7)) return NULL;
  return g;
}

/* Source-level argument homes are physical private stack slots on the
 * admitted SysV word ABI. Do not forgive stores to arbitrary FRAME_ADDR,
 * particularly incoming stack arguments or escaped addresses. */
static int hcrt_stock_word_arg_home(const AirFunction *f,const AirValue *v) {
  if (v->op!=AIR_STORE || v->aux!=8 || v->imm ||
      v->a>=f->nv || v->b>=f->nv || f->neg_span<16 || f->argc>6 || f->param_stack ||
      f->is_vararg || f->ret_f64 || f->sysv_ret_abi) return 0;
  const AirValue *base=&f->v[v->a], *arg=&f->v[v->b];
  return base->op==AIR_FRAME_ADDR && !base->aux &&
         arg->op==AIR_ARG && hcrt_word(arg->type) && arg->imm<f->argc &&
         (!f->param_f64 || !f->param_f64[arg->imm]) &&
         base->imm==16+8*arg->imm && base->imm<=(uint64_t)f->neg_span;
}

enum { READ_N=32 };
enum { RD_NONE,RD_CONST,RD_SLOT,RD_BASE,RD_VALUE,RD_FRAME };
typedef struct { uint64_t bits; unsigned kind; } HcrtReadValue;

/* Partial evaluation of address arithmetic only. RD_VALUE is a symbolic
 * runtime load, never supplied with the global's initializer. There is
 * exactly one live block; the single optional trailing zero return has
 * no predecessor, no address-taken label and no instructions with effects. */
static int hcrt_stock_read_recipe(const AirFunction *f,const HcrtStockRead *src,
                                 uint64_t arg,int64_t *addend,uint64_t *bias) {
  if (!f || f->argc!=1 || !f->nv || f->nv>READ_N || !f->nb || f->nb>2 ||
      f->nvars || f->ncalls || f->ncall_args || f->nasms || f->npins ||
      f->nswitches || f->nswitch_cases || f->has_setjmp || f->bc_fail_fn ||
      f->extra_frame || !air_valid(f)) return 0;
  const AirBlock *b=&f->block[0];
  if (b->start || b->exit!=AIR_RET) return 0;
  if (f->nb>1) {
    const AirBlock *end=&f->block[1];
    if (end->start!=b->end || end->end!=f->nv || end->end!=end->start+1 ||
        end->exit!=AIR_RET || end->result!=end->start ||
        f->v[end->start].op!=AIR_IMM || f->v[end->start].imm) return 0;
  }
  HcrtReadValue z[READ_N]={0};
  uint64_t off=0;
  unsigned slots=0, reads=0, homes=0;
  for (unsigned i=0;i<b->end;++i) {
    const AirValue *v=&f->v[i];
    if (!hcrt_word(v->type)) return 0;
    HcrtReadValue a={0}, c={0};
    switch (v->op) {
    case AIR_NOP: break;
    case AIR_ARG:
      if (v->imm) return 0;
      z[i]=(HcrtReadValue){arg,RD_CONST};
      break;
    case AIR_IMM:
      z[i]=(HcrtReadValue){v->imm,RD_CONST};
      break;
    case AIR_FRAME_ADDR:
      if (v->aux || v->imm!=16) return 0;
      z[i]=(HcrtReadValue){v->imm,RD_FRAME};
      break;
    case AIR_STORE:
      if (++homes!=1 || !hcrt_stock_word_arg_home(f,v)) return 0;
      break;
    case AIR_COPY:
      if (v->a>=i || z[v->a].kind==RD_NONE || z[v->a].kind==RD_FRAME) return 0;
      z[i]=z[v->a];
      break;
    case AIR_DATA_ADDR:
      if ((unsigned)v->aux!=src->slot || v->imm) return 0;
      z[i]=(HcrtReadValue){(uint64_t)src->data.addend,RD_SLOT};
      break;
    case AIR_LOAD:
      if (v->a>=i || v->imm || (v->aux!=8 && v->aux!=24)) return 0;
      a=z[v->a];
      if (a.kind==RD_SLOT) {
        if (++slots!=1) return 0;
        z[i]=(HcrtReadValue){a.bits,RD_BASE};
      } else if (a.kind==RD_BASE) {
        if (++reads!=1 || (a.bits&7) || a.bits>INT32_MAX || a.bits>src->size-8) return 0;
        off=a.bits;
        z[i]=(HcrtReadValue){0,RD_VALUE};
      } else return 0;
      break;
    case AIR_ADD: case AIR_AND: case AIR_SHL:
      if (v->a>=i || v->b>=i || v->aux || v->imm) return 0;
      a=z[v->a]; c=z[v->b];
      if (a.kind==RD_CONST && c.kind!=RD_CONST) {
        HcrtReadValue swap=a; a=c; c=swap;
      }
      if (c.kind!=RD_CONST) return 0;
      if (v->op==AIR_ADD) {
        if ((a.kind!=RD_CONST && a.kind!=RD_BASE && a.kind!=RD_VALUE) ||
            (a.kind==RD_BASE && UINT64_MAX-a.bits<c.bits)) return 0;
        z[i]=(HcrtReadValue){a.bits+c.bits,a.kind};
      } else if (a.kind!=RD_CONST) return 0;
      else if (v->op==AIR_AND) z[i]=(HcrtReadValue){a.bits&c.bits,RD_CONST};
      else {
        /* SHL is not commutative: its original operands must be constants. */
        if (z[v->a].kind!=RD_CONST || c.bits>=64) return 0;
        z[i]=(HcrtReadValue){a.bits<<c.bits,RD_CONST};
      }
      break;
    default: return 0;
    }
  }
  if (slots!=1 || reads!=1 || b->result>=b->end || z[b->result].kind!=RD_VALUE)
    return 0;
  *addend=(int64_t)off;
  *bias=z[b->result].bits;
  return 1;
}

static int hcrt_stock_read_insert(HcrtStockJob *job,AirFunction *f,unsigned k,
                                  unsigned at,const HcrtStockRead *read,
                                  int64_t off,uint64_t bias) {
  if (k || job->ndata>=STOCK_INPUTS || f->nv+4>f->vcap) return 0;
  /* Admit the first externally visible operation in the caller's entry
   * block only. Keep the actual data read an ordered AIR memory event when
   * replacing the stronger opaque native call. */
  for (unsigned i=f->block[k].start;i<at;++i) {
    const AirValue *v=&f->v[i];
    if (hcrt_stock_word_arg_home(f,v)) continue;
    switch (v->op) {
    case AIR_NOP: case AIR_ARG: case AIR_FRAME_ADDR: case AIR_SHORT_ADDR:
    case AIR_IMM: case AIR_COPY:
      break;
    case AIR_ADD: case AIR_SUB: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR:
      if (!hcrt_word(v->type)) return 0;
      break;
    default: return 0;
    }
  }
  const AirValue old=f->v[at];
  HcrtNativeData d=read->data;
  d.addend=off;
  if (!hcrt_native_data_supported(&d)) return 0;
  AirValue vals[4]={
    {.op=AIR_DATA_ADDR,.type=AIR_I64,.aux=(int)job->ndata,.line=old.line},
    {.op=AIR_LOAD,.type=AIR_I64,.a=at,.aux=8,.line=old.line},
    {.op=AIR_LOAD,.type=old.type,.a=at+1,.aux=8|AIR_MEM_VOLATILE,.line=old.line},
    {.op=AIR_IMM,.type=old.type,.imm=bias,.line=old.line},
  };
  if (!air_inline_insert_values(f,k,at,vals,4)) return 0;
  f->v[at+4]=(AirValue){.op=AIR_ADD,.type=old.type,
                  .a=at+2,.b=at+3,.line=old.line,.debug_location=old.debug_location};
  job->data[job->ndata++]=d;
  return 1;
}
