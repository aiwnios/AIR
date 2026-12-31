/* Native sanitizer instrumentation before CIR optimizations. */
#include "cir.h"
#include <stdio.h>
#include <limits.h>
#include "../sanitize_contract.h"

static const CirType u64 = {
  .kind = CIR_INT, .flags = CIR_UNSIGNED, .bits = 64, .size = 8, .align = 8
};
static const CirType ptr = {
  .kind = CIR_PTR, .flags = CIR_UNSIGNED, .bits = 64, .size = 8, .align = 8
};
static CirId imm(CirFn *f, CirId b, uint64_t n, SrcLoc l) {
  return cir_push(f,b,(CirInst){.op=CIR_CONST,.type=u64,.imm=n,.loc=l});
}
static CirId cast64(CirFn *f,CirId b,CirId x,SrcLoc l) {
  return cir_push(f,b,(CirInst){.op=CIR_CAST,.type=u64,.a=x,.loc=l});
}
static CirId call_result(CirFn *f,CirId b,const char *name,CirType result,
                         const CirId *args,const CirType *types,unsigned n,SrcLoc l) {
  CirCall *c = cir_call_typed_args(args,types,n);
  return cir_push(f,b,(CirInst){.op=CIR_CALL,.type=result,.sym=name,.call=c,.loc=l});
}
static void call(CirFn *f,CirId b,const char *name,const CirId *args,const CirType *types,unsigned n,SrcLoc l) {
  (void)call_result(f,b,name,(CirType){.kind=CIR_VOID},args,types,n,l);
}
static CirId call_word(CirFn *f,CirId b,const char *name,const CirId *args,const CirType *types,unsigned n,SrcLoc l) {
  return call_result(f,b,name,u64,args,types,n,l);
}
static void unpoison_stack(CirFn *f,CirId b,CirId high,SrcLoc l) {
  CirId low = cir_push(f,b,(CirInst){.op=CIR_STACK_SAVE,.type=ptr,.loc=l});
  CirId args[] = {low, high};
  const CirType ts[] = {ptr, ptr};
  call(f,b,"__asan_allocas_unpoison",args,ts,2,l);
}
static void poison_dynamic(CirFn *f,CirId b,CirId object,CirId size,SrcLoc l) {
  const CirId a[] = {object, size};
  const CirType ts[] = {ptr, u64};
  call(f,b,"__asan_alloca_poison",a,ts,2,l);
}
static void address_check(CirModule *m,CirFn *f,CirId b,CirId a,uint64_t size,bool write,SrcLoc l) {
  if (!a||!size)return;
  CirId args[] = {a, imm(f,b,size,l)};
  CirType ts[] = {ptr, u64};
  bool recover = (m->sanitizer_recover&AIR_SAN_ADDRESS) != 0;
  call(f,b,write?(recover?"__asan_storeN_noabort":"__asan_storeN"):(recover?"__asan_loadN_noabort":"__asan_loadN"),args,ts,2,l);
}
void cir_asan_scope_marker(CirFn *f,CirId b,CirId object,uint64_t size,bool end,SrcLoc l) {
  if (!object||!size)return;
  CirId args[] = {object, imm(f,b,size,l)};
  const CirType ts[] = {ptr, u64};
  /* The postpass removes markers for unwrapped/fallback stack objects. */
  call(f,b,end?"__air_asan_scope_end":"__air_asan_scope_begin",args,ts,2,l);
}
static void keep(CirFn *f,CirId b,CirInst i) {
  CirId next = f->next_id;
  cir_push(f,b,i);
  f->next_id = next;
  f->blocks[b-1].inst[f->blocks[b-1].len-1].id = i.id;
}
static const char *path_symbol(CirModule *m,const char *path) {
  if (!path)path = "<unknown>";
  if (m->sanitizer_last_path&&(m->sanitizer_last_path==path||!strcmp(m->sanitizer_last_path,path)))return m->sanitizer_last_symbol;
  size_t n = strlen(path)+1;
  const char *sym = NULL;
  for (size_t j=0;j<m->ndata;++j) {
    const CirData *d = &m->data[j];
    if (d->name&&strncmp(d->name,".Lair_ubsan_file_",17)==0&&d->bytes&&d->size==n&&memcmp(d->bytes,path,n)==0) {
      sym = d->name;
      break;
    }
  }
  if (!sym) {
    char *name = fe_alloc(64);
    snprintf(name,64,".Lair_ubsan_file_%zu",m->sanitizer_next_string++);
    unsigned char *bytes = fe_alloc(n);
    memcpy(bytes,path,n);
    cir_add_data(m,(CirData){.name=name,.size=n,.align=1,.bytes=bytes,.internal=true,.readonly=true});
    sym = name;
  }
  for (size_t j=0;j<m->ndata;++j)if (m->data[j].name==sym||!strcmp(m->data[j].name,sym)) {
    m->sanitizer_last_path = (const char *)m->data[j].bytes;
    break;
  }
  m->sanitizer_last_symbol = sym;
  return sym;
}
void cir_ubsan_check(CirModule *m,CirFn *f,CirId b,unsigned op,unsigned width,unsigned flags,CirId a,CirId z,SrcLoc l) {
  if (m->sanitizer_recover&AIR_SAN_UNDEFINED)flags |= AIR_UB_RECOVER;
  CirId file = cir_push(f,b,(CirInst){.op=CIR_SYMBOL,.type=ptr,.sym=path_symbol(m,l.path),.loc=l});
  CirId av = a ? cast64(f,b,a,l) : imm(f,b,0,l), bv = z ? cast64(f,b,z,l) : imm(f,b,0,l);
  CirId args[] = {
    imm(f,b,op,l), imm(f,b,width,l), imm(f,b,flags,l), av, bv, file, imm(f,b,l.line,l),
    imm(f,b,l.column,l)
  };
  const CirType ts[] = {u64, u64, u64, u64, u64, ptr, u64, u64};
  call(f,b,"__air_ubsan_check",args,ts,8,l);
}
void cir_ubsan_float_check(CirModule *m,CirFn *f,CirId b,CirId a,unsigned source_bits,unsigned dest_bits,bool uns,SrcLoc l) {
  CirType fp64 = {
    .kind = CIR_FLOAT, .bits = 64, .size = 8, .align = 8
  };
  if (source_bits==32)a = cir_push(f,b,(CirInst){.op=CIR_CAST,.type=fp64,.a=a,.loc=l});
  CirId file = cir_push(f,b,(CirInst){.op=CIR_SYMBOL,.type=ptr,.sym=path_symbol(m,l.path),.loc=l});
  unsigned flags = (uns
                    ? AIR_UB_UNSIGNED : 0)
      | ((m->sanitizer_recover&AIR_SAN_UNDEFINED) ? AIR_UB_RECOVER : 0);
  CirId args[] = {
    a, imm(f,b,dest_bits,l), imm(f,b,flags,l), file, imm(f,b,l.line,l), imm(f,b,l.column,l)
  };
  const CirType ts[] = {fp64, u64, u64, ptr, u64, u64};
  call(f,b,"__air_ubsan_float_cast",args,ts,6,l);
}
/* ASan's version-8 global descriptor (64-bit GNU ELF ABI). Keep padding
 * outside st_size, retain the original bytes/relocs and alignment contract,
 * and use a local alias for registration so ELF interposition cannot poison
 * some other definition. TLS/weak/user-section objects need independent ABI
 * handling and are intentionally not registered by this first implementation. */
static void write_u64(unsigned char *p,uint64_t v) {
  for (unsigned n=0;n<8;++n)p[n] = (unsigned char)(v >> (8*n));
}
static void registration_entry(CirModule *m,const char *name,const char *array,const char *fn) {
  CirReloc *r = fe_alloc(sizeof(*r));
  *r = (CirReloc){.width = 8, .symbol = fn};
  cir_add_data(m,(CirData){.name=name,.size=8,.align=8,.relocs=r,.nrelocs=1,.section=array,.internal=true});
}
static void asan_globals(CirModule *m,const char *input) {
  size_t count = m->ndata, ng = 0;
  if (count) {
    m->asan_global_tail = fe_alloc(count*sizeof(size_t));
    memset(m->asan_global_tail,0,count*sizeof(size_t));
    m->asan_global_count = count;
  }
  for (size_t j=0;j<count;++j) {
    CirData *d = &m->data[j];
    if (!d->size||d->size>SIZE_MAX-64||d->tls||d->weak||d->section||!d->name)continue;
    if (!strncmp(d->name,".Lair_ubsan_file_",17))continue;
    size_t padded = (d->size+63)&~(size_t)31;
    m->asan_global_tail[j] = padded-d->size;
    if (d->align<32)d->align = 32;
    ++ng;
  }
  const char *table = ".Lair_asan_globals";
  if (ng) {
    if (ng>SIZE_MAX/64||ng>SIZE_MAX/(3*sizeof(CirReloc)))fe_error((SrcLoc){0},"ASan global metadata overflow");
    unsigned char *image = fe_alloc(ng*64);
    memset(image,0,ng*64);
    CirReloc *relocs = fe_alloc(ng*3*sizeof(*relocs));
    size_t nr = 0, idx = 0;
    const char *module = path_symbol(m,input);
    for (size_t j=0;j<count;++j) {
      size_t tail = m->asan_global_tail[j];
      if (!tail)continue;
      /* m->data may reallocate when names are interned. Copy only stable fields. */
      CirData original = m->data[j];
      char *alias = fe_alloc(64);
      snprintf(alias,64,".Lair_asan_object_%zu",j);
      cir_add_link(m,(CirLink){.name=alias,.target=original.name,.internal=true});
      const char *name = path_symbol(m,original.name);
      size_t off = idx++*64;
      relocs[nr++] = (CirReloc){.offset = off, .width = 8, .symbol = alias};
      write_u64(image+off+8,original.size);
      write_u64(image+off+16,original.size+tail);
      relocs[nr++] = (CirReloc){.offset = off+24, .width = 8, .symbol = name};
      relocs[nr++] = (CirReloc){.offset = off+32, .width = 8, .symbol = module};
    }
    cir_add_data(m,(CirData){.name=table,.size=ng*64,.align=32,.bytes=image,.relocs=relocs,.nrelocs=nr,.internal=true});
  }
  SrcLoc l = {.path = input};
  CirType v = {.kind = CIR_VOID};
  const CirType ts[] = {ptr, u64};
  CirFn *init = cir_function(m,".Lair_asan_init",v,NULL,0,true,false);
  CirId b = cir_block(init);
  call(init,b,"__asan_init",NULL,NULL,0,l);
  call(init,b,"__asan_version_mismatch_check_v8",NULL,NULL,0,l);
  if (ng) {
    CirId args[] = {
      cir_push(init,b,(CirInst){.op=CIR_SYMBOL,.type=ptr,.sym=table,.loc=l}),
      imm(init,b,ng,l)
    };
    call(init,b,"__asan_register_globals",args,ts,2,l);
  }
  cir_push(init,b,(CirInst){.op=CIR_RETURN,.type=v,.loc=l});
  registration_entry(m,".Lair_asan_init_entry",".init_array.00099",init->name);
  if (ng) {
    CirFn *fini = cir_function(m,".Lair_asan_fini",v,NULL,0,true,false);
    b = cir_block(fini);
    CirId args[] = {
      cir_push(fini,b,(CirInst){.op=CIR_SYMBOL,.type=ptr,.sym=table,.loc=l}),
      imm(fini,b,ng,l)
    };
    call(fini,b,"__asan_unregister_globals",args,ts,2,l);
    cir_push(fini,b,(CirInst){.op=CIR_RETURN,.type=v,.loc=l});
    registration_entry(m,".Lair_asan_fini_entry",".fini_array.00099",fini->name);
  }
}
/* Preserve existing value IDs and lexical scope metadata. New IDs occupy only
   the tail of the ID domain. Every generated check is sequenced before the
   source operation; effectful calls cannot be dropped by scalar optimization. */
void cir_instrument_sanitizers(CirModule *m,unsigned enabled,bool wrapv,const char *input) {
  (void)wrapv;
  m->sanitizer_last_path = NULL;
  m->sanitizer_last_symbol = NULL;
  for (size_t fi=0;fi<m->len;++fi) {
    CirFn *f = m->fns[fi];
    typedef struct {
      CirId raw, chosen, object;
      uint64_t size;
    } Zone;
    Zone *zones = NULL;
    size_t nz = 0;
    bool safe_stack = (enabled&AIR_SAN_ADDRESS) && !f->gnu_setjmp
        && !f->has_musttail;
    bool fixed = safe_stack, has_vla = false, has_alloca = false;
    if (safe_stack) {
      /* The fixed objects must dominate all normal exits. Nonlocal exits
         and mixed VLA/function-lifetime alloca require a distinct policy. */
      for (size_t n=0;n<f->len;++n)for (size_t k=0;k<f->blocks[n].len;++k) {
        const CirInst *i = f->blocks[n].inst+k;
        if (i->op==CIR_LOCAL&&n!=0)fixed = false;
        if (i->op==CIR_VLA_ALLOC)has_vla = true;
        if (i->op==CIR_ALLOCA)has_alloca = true;
        if (i->op==CIR_GNU_LONGJMP||(i->op==CIR_CALL&&cir_returns_twice(i)))safe_stack =
            false;
      }
    }
    bool stack = fixed && safe_stack;
    bool dynamic = safe_stack && (has_vla || has_alloca);
    CirId entry = 0;
    if (stack) {
      zones = calloc(f->blocks[0].len,sizeof(*zones));
      if (!zones)fe_error(f->loc,"sanitizer stack zone allocation failed");
    }
    for (size_t n=0;n<f->len;++n) {
      CirBlock old = f->blocks[n];
      CirId b = (CirId)n+1;
      f->blocks[n] = (CirBlock){
        .scope = old.scope, .scope_mixed = old.scope_mixed
      };
      if (dynamic&&!n)entry = cir_push(f,b,(CirInst){.op=CIR_STACK_SAVE,.type=ptr,.loc=f->loc});
      for (size_t k=0;k<old.len;++k) {
        CirInst i = old.inst[k];
        CirType t = i.type;
        SrcLoc l = i.loc;
        if (i.op==CIR_CALL&&i.sym&&(!strcmp(i.sym,"__air_asan_scope_begin")||!strcmp(i.sym,"__air_asan_scope_end"))) {
          bool wrapped = false;
          CirId object = cir_nargs(&i) == 2 ? cir_arg(&i,0) : 0;
          for (size_t z=0;z<nz;++z)if (zones[z].object==object) {
            wrapped = true;
            break;
          }
          if (wrapped)keep(f,b,i);
          continue;
        }
        if (stack&&i.op==CIR_LOCAL&&!(i.subop&CIR_LOCAL_NO_ESCAPE)&&i.imm&&i.imm<=UINT_MAX-256&&i.hi<=128) {
          uint64_t left = i.hi > 32 ? i.hi : 32;
          uint64_t total = left+((i.imm+7)&~UINT64_C(7))+32;
          CirInst raw = i;
          raw.imm = total;
          raw.hi = left;
          raw.subop = 0;
          CirId base = cir_push(f,b,raw);
          char description[128];
          char object[48];
          snprintf(object,sizeof(object),"local:%u",l.line);
          snprintf(description,sizeof(description),"1 %llu %llu %zu %s",(unsigned long long)left,(unsigned long long)i.imm,strlen(object),object);
          CirId desc = cir_push(f,b,(CirInst){.op=CIR_SYMBOL,.type=ptr,.sym=path_symbol(m,description),.loc=l});
          CirId pc = cir_push(f,b,(CirInst){.op=CIR_SYMBOL,.type=ptr,.sym=f->name,.subop=CIR_SYM_FUNC,.loc=l});
          CirId args[] = {
            base, imm(f,b,total,l), imm(f,b,left,l), imm(f,b,i.imm,l), desc, pc
          };
          const CirType ts[] = {ptr, u64, u64, u64, ptr, ptr};
          CirId chosen = call_word(f,b,"__air_asan_stack_acquire",args,ts,6,l);
          chosen = cir_push(f,b,(CirInst){.op=CIR_CAST,.type=ptr,.a=chosen,.loc=l});
          CirId shift = imm(f,b,left,l);
          keep(f,b,(CirInst){.op=CIR_PTRADD,.type=i.type,.a=chosen,.b=shift,.id=i.id,.loc=l});
          zones[nz++] = (Zone){base, chosen, i.id, total};
          continue;
        }
        if (dynamic&&(i.op==CIR_VLA_ALLOC||i.op==CIR_ALLOCA)) {
          uint64_t align = i.op == CIR_VLA_ALLOC && i.hi > 32 ? i.hi : 32;
          CirId size = cast64(f,b,i.a,l);
          CirId size_args[] = {size, imm(f,b,2*align+32,l)};
          const CirType st[] = {u64, u64};
          CirId total = call_word(f,b,"__air_sanitize_stack_size",size_args,st,2,l);
          CirInst raw = i;
          raw.a = total;
          if (i.op==CIR_VLA_ALLOC)raw.hi = align;
          CirId base = cir_push(f,b,raw);
          /* ALLOCA promises 16B, while shadow stack poisoning requires >=32B.
             Round inside the reserved left padding without changing ABI floor. */
          if (i.op==CIR_ALLOCA) {
            CirId u = cast64(f,b,base,l);
            u = cir_push(f,b,(CirInst){.op=CIR_ADD,.type=u64,.a=u,.b=imm(f,b,align-1,l),.loc=l});
            u = cir_push(f,b,(CirInst){.op=CIR_AND,.type=u64,.a=u,.b=imm(f,b,~(align-1),l),.loc=l});
            base = cir_push(f,b,(CirInst){.op=CIR_CAST,.type=ptr,.a=u,.loc=l});
          }
          keep(f,b,(CirInst){.op=CIR_PTRADD,.type=i.type,.a=base,.b=imm(f,b,align,l),.id=i.id,.loc=l});
          poison_dynamic(f,b,i.id,size,l);
          continue;
        }
        if (dynamic&&i.op==CIR_STACK_RESTORE) {
          /* Mixed alloca/VLA uses the backend's selected physical floor,
             not the source mark. Emit cleanup after that selection. */
          if (has_alloca)i.subop = 1;
          else unpoison_stack(f,b,i.a,l);
        }
        if (dynamic&&i.op==CIR_RETURN)unpoison_stack(f,b,entry,l);
        if (stack&&i.op==CIR_RETURN)for (size_t z=0;z<nz;++z) {
          CirId args[] = {
            zones[z].raw, zones[z].chosen, imm(f,b,zones[z].size,l)
          };
          const CirType ts[] = {ptr, ptr, u64};
          call(f,b,"__air_asan_stack_release",args,ts,3,l);
        }
        if (enabled&AIR_SAN_UNDEFINED) {
          if (i.op==CIR_SOURCE_UNREACHABLE) {
            cir_ubsan_check(m,f,b,AIR_UB_UNREACHABLE,64,AIR_UB_UNSIGNED,0,0,l);
            i.op = CIR_UNREACHABLE;
          }
          if ((i.op==CIR_LOAD||i.op==CIR_STORE)&&t.size&&!(t.flags&CIR_SEG_MASK))cir_ubsan_check(m,f,b,AIR_UB_NULL,64,AIR_UB_UNSIGNED,i.a,0,l);
          else if (i.op==CIR_COPY&&t.size) {
            cir_ubsan_check(m,f,b,AIR_UB_NULL,64,AIR_UB_UNSIGNED,i.a,0,l);
            cir_ubsan_check(m,f,b,AIR_UB_NULL,64,AIR_UB_UNSIGNED,i.b,0,l);
          }
        }
        if (enabled&AIR_SAN_ADDRESS) {
          if ((i.op==CIR_LOAD||i.op==CIR_STORE)&&!(t.flags&CIR_SEG_MASK))address_check(m,f,b,i.a,t.size,i.op==CIR_STORE,l);
          else if (i.op==CIR_COPY) {
            address_check(m,f,b,i.b,t.size,false,l);
            address_check(m,f,b,i.a,t.size,true,l);
          }
          else if (i.op==CIR_VECTOR_MEM)address_check(m,f,b,i.a,i.id?t.size:i.hi,!i.id,l);
          else if (i.op==CIR_ATOMIC_OP&&i.a&&i.imm<C_ATOMIC_THREAD_FENCE)address_check(m,f,b,i.a,t.size,i.imm!=C_ATOMIC_LOAD,l);
          else if (i.op==CIR_VECTOR_MOVNTDQ)address_check(m,f,b,i.a,16,true,l);
          if (i.op==CIR_GNU_LONGJMP||(i.op==CIR_CALL&&i.sym&&(!strcmp(i.sym,"longjmp")||!strcmp(i.sym,"siglongjmp")||!strcmp(i.sym,"_longjmp")||!strcmp(i.sym,"abort")||!strcmp(i.sym,"exit")||!strcmp(i.sym,"_Exit")||!strcmp(i.sym,"pthread_exit"))))
          call(f,b,"__asan_handle_no_return",NULL,NULL,0,l);
        }
        if ((enabled&AIR_SAN_UNDEFINED)&&i.op==CIR_LOAD&&(t.flags&CIR_BOOL)&&t.size==1&&!(t.flags&CIR_SEG_MASK)) {
          /* Inspect the stored representation before normalization. Exactly
             one read even for volatile and atomic _Bool storage. */
          CirInst raw = i;
          raw.type = (CirType){
            .kind = CIR_INT,
            .flags = (uint8_t)(CIR_UNSIGNED | (t.flags&(CIR_VOLATILE
                | CIR_ATOMIC))), .bits = 8, .size = 1, .align = 1
          };
          CirId bytes = cir_push(f,b,raw);
          cir_ubsan_check(m,f,b,AIR_UB_BOOL,8,AIR_UB_UNSIGNED,bytes,0,l);
          keep(f,b,(CirInst){.op=CIR_CAST,.type=i.type,.a=bytes,.id=i.id,.loc=l});
          continue;
        }
        keep(f,b,i);
      }
      free(old.inst);
    }
    free(zones);
  }
  if (enabled&AIR_SAN_ADDRESS)asan_globals(m,input);
}
