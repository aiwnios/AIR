/* Separate output consumer for typed, pre-register-allocation HolyC AIR.
 * Does not replace native Cmp or participate in loading an HCRT image. */
enum { HCL_PUBLIC = 1u << 24, HCL_MAX_SYMBOLS = 128, HCL_MAX_VALUES = 4096 };
typedef struct {
  char name[64];
  const HcCHash *binding;
  unsigned arity, defined, data, public;
} HclSymbol;
typedef struct {
  HcCHashTable *table;
  const char *path;
  FILE *out;
  HclSymbol sym[HCL_MAX_SYMBOLS];
  unsigned nsym, ndef;
  int failed;
} HclModule;
static _Thread_local HclModule *hcl_module;

static int hcl_ident(const char *s) {
  if (!s || !*s) return 0;
  for (unsigned i=0; i<63; ++i) {
    unsigned c=(unsigned char)s[i];
    if (!c) return 1;
    if (!(c=='_' || (c>='A' && c<='Z') || (c>='a' && c<='z') ||
          (i && c>='0' && c<='9'))) return 0;
  }
  return !s[63];
}

static int hcl_word(const HcCHashClass *c) {
  return c && c->size == 8 && !c->ptr_stars_cnt &&
         (c->base.base.type & HC_HTT_INTERNAL_TYPE) &&
         (c->raw_type == RT_I64i || c->raw_type == RT_U64i);
}

static int hcl_proto(const HcCHashFun *fun) {
  if (!fun || !hcl_word(fun->return_class) || fun->base.ptr_stars_cnt ||
      fun->arg_cnt > 6 || (fun->base.flags & 0x7f00u)) return 0;
  const HcCMemberLst *p=fun->base.member_lst_and_root;
  for (unsigned i=0; i<fun->arg_cnt; ++i,p=p->next)
    if (!p || (p->flags & (HC_MLF_FUN|HC_MLF_DOT_DOT_DOT)) ||
        p->dim.next || !hcl_word(p->member_class))
      return 0;
  return 1;
}

static const HcCHash *hcl_bound(HclModule *m, const char *name) {
  unsigned slot=(uint64_t)HcHashMix(HcHashStr((const uint8_t *)name)) & (uint64_t)m->table->mask;
  for (const HcCHash *s=m->table->body[slot]; s; s=s->next)
    if ((s->type & (HC_HTT_FUN|HC_HTT_GLBL_VAR)) && !strcmp((const char *)s->str,name))
      return s;
  return NULL;
}
static void hcl_reject(HclModule *m,const char *name,const char *why) {
  if (!m->failed) fprintf(stderr,"HolyC LLVM: %s (%s)\n",why,name?name:"module");
  m->failed=1;
}
static HclSymbol *hcl_symbol(HclModule *m, const HcCHash *binding,
                             unsigned data, unsigned arity) {
  const char *name=(const char *)binding->str;
  for (unsigned i=0; i<m->nsym; ++i) {
    HclSymbol *p=&m->sym[i];
    if (!strcmp(p->name,name))
      return p->data==data && p->arity==arity && p->binding==binding ? p : NULL;
  }
  if (m->nsym==HCL_MAX_SYMBOLS) return NULL;
  HclSymbol *p=&m->sym[m->nsym++];
  strcpy(p->name,name);
  p->binding=binding; p->data=data; p->arity=arity;
  return p;
}

static void hcl_params(FILE *out,unsigned n,int names) {
  for (unsigned j=0; j<n; ++j) {
    fputs(j?", i64":"i64",out);
    if (names) fprintf(out," %%p%u",j);
  }
}

/* A slot is a symbolic source import, never a native address or instruction
 * stream. It must bind in this Cmp scope, not to an HCRT/runtime symbol. */
static const HcCHash *hcl_reloc(HclModule *m,const AirLower *al,int idx,DataKind kind) {
  if (idx<0 || idx>=al->ndata) return NULL;
  const DataItem *d=&al->data[idx];
  if (d->kind!=kind || !d->misc || CL_MiscLo(d->misc) || CL_RelocAddend(d->misc)) return NULL;
  const char *name=CL_RelocName(d->misc);
  return hcl_ident(name)?hcl_bound(m,name):NULL;
}

static int hcl_air_word(AirType t) { return t==AIR_I64 || t==AIR_U64 || t==AIR_BOOL; }

/* All LLVM SSA names remain block-local, as in AIR. Stack words and AIR
 * virtual slots are addressable allocas for the LLVM optimizer to promote. */
static const char *hcl_body(HclModule *m,const AirLower *al) {
  const AirFunction *f=&al->f;
  FILE *out=m->out;
  enum { NONE, WORD, FRAME, SLOT, FUN, GLOBAL };
  struct { uint8_t kind; const HcCHash *sym; } rep[HCL_MAX_VALUES]={0};
  static const char *const cmp[]={"eq","ne","slt","sle","sgt","sge","ult","ule","ugt","uge"};
#define W(x) (rep[(x)].kind==WORD)
#define V(n) ((unsigned)(n))
  int top=16+f->neg_span;
  int bytes=f->frame_size+top;
  fprintf(out,"entry:\n  %%frame = alloca [%d x i8], align 8\n",bytes);
  for(unsigned j=0;j<f->nvars;++j) {
    if(!hcl_air_word(f->vars[j].type)) return "non-word virtual slot";
    fprintf(out,"  %%s%u = alloca i64, align 8\n",j);
  }
  fputs("  br label %b0\n",out);
  for(unsigned k=0;k<f->nb;++k) {
    const AirBlock *b=&f->block[k];
    fprintf(out,"b%u:\n",k);
    for(unsigned i=b->start;i<b->end;++i) {
      const AirValue *v=&f->v[i];
      if(v->op==AIR_NOP) continue;
      if(!hcl_air_word(v->type)) return "non-word AIR value";
      rep[i].kind=WORD;
      const char *bin=NULL;
      switch(v->op) {
      case AIR_ARG:
        if(v->imm>=f->argc || v->aux) return "non-word argument";
        fprintf(out,"  %%v%u = add i64 %%p%u, 0\n",i,V(v->imm)); break;
      case AIR_IMM:
        fprintf(out,"  %%v%u = add i64 0, %llu\n",i,(unsigned long long)v->imm); break;
      case AIR_ZERO: /* Integer zero predicate, not a constant materialization. */
        if(!W(v->a)) return "non-word zero predicate";
        fprintf(out,"  %%zero%u = icmp eq i64 %%v%u, 0\n  %%v%u = zext i1 %%zero%u to i64\n",
                i,v->a,i,i); break;
      case AIR_COPY:
      case AIR_NEG:
      case AIR_BNOT:
        if(!W(v->a)) return "escape of an address";
        if(v->op==AIR_NEG) fprintf(out,"  %%v%u = sub i64 0, %%v%u\n",i,v->a);
        else fprintf(out,"  %%v%u = %s i64 %%v%u, %s\n",i,
                     v->op==AIR_COPY?"add":"xor",v->a,v->op==AIR_COPY?"0":"-1");
        break;
      case AIR_VGET:
        fprintf(out,"  %%v%u = load i64, ptr %%s%u, align 8\n",i,V(v->imm)); break;
      case AIR_VSET:
        if(!W(v->a)) return "escape of an address to a virtual slot";
        rep[i].kind=NONE;
        fprintf(out,"  store i64 %%v%u, ptr %%s%u, align 8\n",v->a,V(v->imm)); break;
      case AIR_ADD: bin="add"; break;
      case AIR_SUB: bin="sub"; break;
      case AIR_MUL: bin="mul"; break;
      case AIR_AND: bin="and"; break;
      case AIR_OR: bin="or"; break;
      case AIR_XOR: bin="xor"; break;
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
        if(!W(v->a) || !W(v->b)) return "invalid shift";
        fprintf(out,"  %%mask%u = and i64 %%v%u, 63\n  %%v%u = %s i64 %%v%u, %%mask%u\n",
                i,v->b,i,v->op==AIR_SHL?"shl":v->op==AIR_SHR?"lshr":"ashr",v->a,i); break;
      case AIR_ICMP:
        if(!W(v->a)||!W(v->b)||(unsigned)v->aux>=sizeof cmp/sizeof *cmp) return "unsupported comparison";
        fprintf(out,"  %%cmp%u = icmp %s i64 %%v%u, %%v%u\n  %%v%u = zext i1 %%cmp%u to i64\n",
                i,cmp[v->aux],v->a,v->b,i,i); break;
      case AIR_SELECT:
        if(!W(v->a)||!W(v->b)||!W(v->c)) return "invalid select";
        fprintf(out,"  %%sel%u = icmp ne i64 %%v%u, 0\n  %%v%u = select i1 %%sel%u, i64 %%v%u, i64 %%v%u\n",
                i,v->a,i,i,v->b,v->c); break;
      case AIR_FRAME_ADDR: {
        int64_t off=(int64_t)v->imm;
        if(!((off>=-f->frame_size && off<=-8) || (off>=16 && off<=top-8)))
          return "out of frame word";
        rep[i].kind=FRAME;
        fprintf(out,"  %%v%u = getelementptr i8, ptr %%frame, i64 %lld\n",
                i,(long long)(off+f->frame_size));
        break;
      }
      case AIR_SHORT_ADDR:
      case AIR_DATA_ADDR: {
        if(v->imm) return "unsupported relocation addend";
        rep[i].kind=v->op==AIR_SHORT_ADDR?FUN:SLOT;
        rep[i].sym=hcl_reloc(m,al,v->aux,v->op==AIR_SHORT_ADDR?DK_SHORT:DK_RELOC);
        if(!rep[i].sym) return "not a named source binding";
        break;
      }
      case AIR_LOAD:
      case AIR_STORE: {
        if(v->aux!=8 && !(v->op==AIR_LOAD && v->aux==24))
          return "not an ordinary full width load/store";
        if(v->op==AIR_LOAD && rep[v->a].kind==SLOT) {
          const HcCHash *s=rep[v->a].sym;
          rep[i].sym=s;
          if(s->type&HC_HTT_FUN) { rep[i].kind=FUN; break; }
          const HcCHashGlblVar *g=(const HcCHashGlblVar *)s;
          if (!(g->flags & (HC_GVF_EXTERN|HC_GVF_IMPORT)) ||
              (g->flags & (HC_GVF_FUN|HC_GVF_ARRAY|HC_GVF_ALIAS)) ||
              !hcl_word(g->var_class) || !hcl_symbol(m,s,1,0))
            return "not an external word global";
          rep[i].kind=GLOBAL;
          break;
        }
        unsigned kind=rep[v->a].kind;
        char addr[65];
        if(kind==FRAME) snprintf(addr,sizeof addr,"%%v%u",v->a);
        else if(kind==GLOBAL) snprintf(addr,sizeof addr,"@%s",rep[v->a].sym->str);
        else return "unknown memory origin";
        if(v->op==AIR_LOAD) fprintf(out,"  %%v%u = load i64, ptr %s, align 1\n",i,addr);
        else {
          if(!W(v->b)) return "escape of an address to memory";
          rep[i].kind=NONE;
          fprintf(out,"  store i64 %%v%u, ptr %s, align 1\n",v->b,addr);
        }
        break;
      }
      case AIR_CALL: {
        const AirCall *c=&f->calls[v->aux];
        const HcCHash *s=NULL;
        if(c->is_short==1) s=hcl_reloc(m,al,c->short_data_idx,DK_SHORT);
        else if(!c->is_short && rep[v->a].kind==FUN) s=rep[v->a].sym;
        if(!s || !(s->type&HC_HTT_FUN) || c->ret_f64 || c->is_vararg ||
           c->sysv_ret_abi || c->x64_ms_abi || c->x64_tls_gd)
          return "not a named fixed word call";
        const HcCHashFun *fn=(const HcCHashFun *)s;
        if(!hcl_proto(fn) || c->nargs!=fn->arg_cnt || !hcl_symbol(m,s,0,c->nargs))
          return "incompatible call prototype";
        fprintf(out,"  %%v%u = call i64 @%s(",i,s->str);
        for(unsigned j=0;j<c->nargs;++j) {
          const AirCallArg *a=&f->call_args[c->arg_start+j];
          if(a->is_f64 || a->on_stack.size || !W(a->val)) return "non-word call argument";
          fprintf(out,"%si64 %%v%u",j?", ":"",a->val);
        }
        fputs(")\n",out); break;
      }
      default: return air_opcode_name(v->op);
      }
      if(bin) {
        if(!W(v->a)||!W(v->b)) return "escape of an address into arithmetic";
        fprintf(out,"  %%v%u = %s i64 %%v%u, %%v%u\n",i,bin,v->a,v->b);
      }
    }
    switch(b->exit) {
    case AIR_RET:
      if(!W(b->result)) return "non-word return value";
      fprintf(out,"  ret i64 %%v%u\n",b->result); break;
    case AIR_JNZ:
      if(!W(b->result)) return "non-word condition";
      fprintf(out,"  %%cond%u = icmp ne i64 %%v%u, 0\n  br i1 %%cond%u, label %%b%u, label %%b%u\n",
              k,b->result,k,b->target,k+1); break;
    case AIR_JMP: case AIR_NEXT:
      fprintf(out,"  br label %%b%u\n",b->exit==AIR_NEXT?k+1:b->target); break;
    default: return "unsupported terminator";
    }
  }
  fputs("}\n\n",out);
  return NULL;
#undef V
#undef W
}

static void hcl_capture(CCmpCtrl *cc,const AirLower *al) {
  HclModule *m=hcl_module;
  if(m->failed) return;
  const HcCHashFun *decl=(const HcCHashFun *)(uintptr_t)cc->backend_user_data4;
  if(!decl) return; /* Private Cmp BIN patch table rejects top-level executable statements. */
  const HcCHash *binding=&decl->base.base.base;
  const char *name=(const char *)binding->str;
  const AirFunction *f=&al->f;
  if((HcCHashTable *)(uintptr_t)cc->backend_user_data5!=m->table ||
     !hcl_ident(name) || !hcl_proto(decl) || decl->arg_cnt!=f->argc ||
     f->nv>HCL_MAX_VALUES || !f->nb || f->nb>512 || f->nvars>256 ||
     f->ret_f64 || f->is_vararg || f->sysv_ret_abi || f->param_stack ||
     f->npins || f->nasms || f->extra_frame || f->has_setjmp || f->bc_fail_fn ||
     f->frame_size<0 || f->frame_size>4096 || f->neg_span<0 || f->neg_span>4096 ||
     !air_valid(f)) {
    hcl_reject(m,name,"not an admitted fixed-word SysV function"); return;
  }
  for(unsigned i=0;i<f->argc;++i)
    if(f->param_f64[i]) { hcl_reject(m,name,"non-word ABI register"); return; }
  HclSymbol *sym=hcl_symbol(m,binding,0,f->argc);
  if(!sym || sym->defined) { hcl_reject(m,name,"duplicate or incompatible definition"); return; }
  sym->defined=1;
  sym->public=(binding->type & HCL_PUBLIC)!=0;
  ++m->ndef;
  fprintf(m->out,"define %si64 @%s(",sym->public?"":"internal ",name);
  hcl_params(m->out,f->argc,1);
  fputs(") {\n",m->out);
  const char *why=hcl_body(m,al);
  if(why) hcl_reject(m,name,why);
}

void AiwnHcLlvmScope(HcCHashTable *table,int64_t op) {
  HclModule *m=hcl_module;
  if(op==0) {
    const char *path=getenv("AIWN_HOLYC_LLVM_OUTPUT");
    if(!path || !*path || !table) return;
    if(m) { hcl_reject(m,NULL,"nested module"); return; }
    m=calloc(1,sizeof *m);
    if(!m) return;
    m->table=table; m->path=path;
    m->out=fopen(path,"wx");
    if(!m->out) { free(m); return; }
    fputs("source_filename = \"Module.HC\"\ntarget triple = \"x86_64-unknown-linux-gnu\"\n\n",m->out);
    hcl_module=m;
  } else if(m && m->table==table) {
    if(op==1 && !m->failed) {
      if(!m->ndef) hcl_reject(m,NULL,"no typed function bodies");
      for(int64_t i=0;i<=table->mask;++i)
        for(const HcCHash *s=table->body[i];s;s=s->next)
          if((s->type&HC_HTT_GLBL_VAR) &&
             !(((const HcCHashGlblVar *)s)->flags & (HC_GVF_EXTERN|HC_GVF_IMPORT)))
            hcl_reject(m,(const char*)s->str,"global definitions are not supported");
      for(unsigned j=0;j<m->nsym && !m->failed;++j) {
        const HclSymbol *s=&m->sym[j];
        if(hcl_bound(m,s->name)!=s->binding)
          hcl_reject(m,s->name,"source binding changed");
        else if(!s->defined && s->data)
          fprintf(m->out,"@%s = external global i64\n",s->name);
        else if(!s->defined) {
          const HcCHashFun *f=(const HcCHashFun *)s->binding;
          if(!(f->base.flags&HC_CF_EXTERN) && !(s->binding->type&HC_HTF_IMPORT)) {
            hcl_reject(m,s->name,"unresolved non-import function"); break;
          }
          fprintf(m->out,"declare i64 @%s(",s->name);
          hcl_params(m->out,s->arity,0);
          fputs(")\n",m->out);
        }
      }
    }
    int err=ferror(m->out);
    if(fclose(m->out) || err || op!=1 || m->failed) remove(m->path);
    free(m); hcl_module=NULL;
  }
}
