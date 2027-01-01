/* Explicit memcpy/memmove/memset/memcmp/memchr builtins never depend on libc,
   including in freestanding translation units. Dynamic bulk copy/set uses
   exact 8-byte chunks at unaligned AMD64 addresses and then byte tails. */
#include "memory_builtin.h"
#include "air/mem_policy.h"
static CV cmemload(CL *c,Type *t,CV base,CV offset,SrcLoc at){
  CV p=cptroff(c,base,offset,at);
  return cload(c,t,p,at);
}
static void cmemstore(CL *c,Type *t,CV base,CV offset,CV value,SrcLoc at){
  CV p=cptroff(c,base,offset,at);cstore(c,t,p,value,at);
}
/* After caller-owned byte truncation, form the same exact word recipe for
 * fixed-size scalar fills, dynamic inline tails and wide vector splats. */
static CV cmem_repeat_word(CL *c,CV byte,bool replicate,SrcLoc at){
  CV word=ccast(c,c->u8,byte,c->u64,at);
  if(replicate)word=cbinary(c,X_MUL,c->u64,word,
                          cint(c,c->u64,UINT64_C(0x0101010101010101),at),at);
  return word;
}
/* This is a fixed byte-range snapshot; callers still own overlap admission
 * for splitting a memcpy into multiple independently ordered chunks. */
static void cmem_fixed_copy(CL *c,CV dst,CV src,unsigned n,SrcLoc at){
  CirType bytes={.kind=CIR_AGG,.size=n,.align=1};
  ci(c,(CirInst){.op=CIR_COPY,.type=bytes,.a=dst,.b=src,.loc=at});
}

/* Select width from the actual function's ISA contract, not host CPUID.
   The ordinary scalar loop is also the exact tail and unsuitable-ISA fallback.
   All wide copies/fills use the existing typed register-SIMD path, including
   the 64-byte AIR_SVEC representation used by the counted-loop vectorizer. */
static unsigned cmem_vector_width(CL *c,bool vol) {
  if(vol||!(c->m->memory_builtin_policy&CIR_MEMORY_NATIVE_BULK)||!c->fn||
     c->fn->type->ms_abi||c->fn->type->preserve_none) return 0;
  unsigned feat=fn_vector_features(c->m->x64_vector_base,fe_var_attrs(c->fn));
  if(feat&(1u<<FE_XF_AVX512F))return 64;
  if(feat&(1u<<FE_XF_AVX2))return 32;
  return 0;
}

static void cmemloop(CL *c,CV dst,CV other,CV n,bool set,bool backward,bool vol,SrcLoc at,CB done){
  CV left=ctmp(c,c->u64,at);
  cstore(c,c->u64,left,n,at);
  Type *word=fe_integer(64,true,4);word->align=1;
  CV repeated=0;
  if(set)repeated=cmem_repeat_word(c,other,true,at);
  unsigned wide=cmem_vector_width(c,vol);
  CB tests[3],bodies[3];
  unsigned widths[3],passes=0;
  if(wide)widths[passes++]=wide;
  widths[passes++]=8;widths[passes++]=1;
  for(unsigned j=0;j<passes;j++)tests[j]=cblock(c);
  for(unsigned j=0;j<passes;j++)bodies[j]=cblock(c);
  cjump(c,tests[0],at);
  for(unsigned pass=0;pass<passes;pass++){
    unsigned width=widths[pass];
    Type *t=width==1?c->u8:word;
    if(vol){Type *q=fe_alloc(sizeof(*q));*q=*t;q->is_volatile=true;t=q;}
    cplace(c,tests[pass],at);
    CV left_now=cload(c,c->u64,left,at),stride=cint(c,c->u64,width,at);
    CV remains=cbinary(c,X_GE,c->u64,left_now,stride,at);
    cbranch(c,remains,bodies[pass],pass+1==passes?done:tests[pass+1],at);
    cplace(c,bodies[pass],at);
    CV after=cbinary(c,X_SUB,c->u64,left_now,stride,at);
    CV offset=backward?after:cbinary(c,X_SUB,c->u64,n,left_now,at);
    if(width>8){
      CV d=cptroff(c,dst,offset,at);
      CirType vec={.kind=CIR_AGG,.size=width,.align=1};
      CV value;
      if(set)
        value=ci(c,(CirInst){.op=CIR_VECTOR_SPLAT,.type=vec,.a=repeated,.imm=8,.loc=at});
      else {
        CV src=cptroff(c,other,offset,at);
        value=ci(c,(CirInst){.op=CIR_VECTOR_MEM,.type=vec,.a=src,.loc=at});
      }
      ci(c,(CirInst){.op=CIR_VECTOR_MEM,.a=d,.b=value,.hi=width,.loc=at});
    }else{
      CV value=set?(width==1?other:repeated):cmemload(c,t,other,offset,at);
      cmemstore(c,t,dst,offset,value,at);
    }
    cstore(c,c->u64,left,after,at);cjump(c,tests[pass],at);
  }
}
/* memcmp and memchr both scan in ascending order, testing n before any
   load. Keep their mismatch/match exits separate, including the result. */
typedef struct { CB test,advance,stop,done;CV pos; } CBoundedScan;
static CBoundedScan cbyte_scan(CL *c,CV index,CV n,SrcLoc at){
  CB test=cblock(c),body=cblock(c),advance=cblock(c),stop=cblock(c),done=cblock(c);
  cjump(c,test,at);cplace(c,test,at);
  CV pos=cload(c,c->u64,index,at),remains=cbinary(c,X_LT,c->u64,pos,n,at);
  cbranch(c,remains,body,done,at);cplace(c,body,at);
  return (CBoundedScan){test,advance,stop,done,pos};
}
static void cbyte_advance(CL *c,CB advance,CB test,CV index,CV pos,SrcLoc at){
  cplace(c,advance,at);
  CV next=cbinary(c,X_ADD,c->u64,pos,cint(c,c->u64,1,at),at);
  cstore(c,c->u64,index,next,at);cjump(c,test,at);
}
static CV cmemcompare(CL *c,CV a,CV b,CV n,SrcLoc at){
  CV index=ctmp(c,c->u64,at),result=ctmp(c,c->sint,at);
  CV zero=cint(c,c->u64,0,at),zero_result=cint(c,c->sint,0,at);
  cstore(c,c->u64,index,zero,at);cstore(c,c->sint,result,zero_result,at);
  CBoundedScan scan=cbyte_scan(c,index,n,at);
  CV left=cmemload(c,c->u8,a,scan.pos,at),right=cmemload(c,c->u8,b,scan.pos,at);
  CV equal=cequal(c,c->u8,left,right,at);
  cbranch(c,equal,scan.advance,scan.stop,at);cbyte_advance(c,scan.advance,scan.test,index,scan.pos,at);
  cplace(c,scan.stop,at);
  CV x=ccast(c,c->u8,left,c->sint,at),y=ccast(c,c->u8,right,c->sint,at);
  CV d=cbinary(c,X_SUB,c->sint,x,y,at);
  cstore(c,c->sint,result,d,at);cjump(c,scan.done,at);cplace(c,scan.done,at);
  return cload(c,c->sint,result,at);
}
/* Match memchr's sequential, first-match access semantics. A wide load
   here could read past a match into a different object or a guard page. */
static CV cmemsearch(CL *c,CV source,CV needle,CV n,SrcLoc at){
  CV index=ctmp(c,c->u64,at),result=ctmp(c,c->ptr,at);
  CV zero=cint(c,c->u64,0,at);
  cstore(c,c->u64,index,zero,at);
  cstore(c,c->ptr,result,ccast(c,c->u64,zero,c->ptr,at),at);
  CBoundedScan scan=cbyte_scan(c,index,n,at);
  CV address=cptroff(c,source,scan.pos,at),byte=cload(c,c->u8,address,at);
  cbranch(c,cequal(c,c->u8,byte,needle,at),scan.stop,scan.advance,at);
  cbyte_advance(c,scan.advance,scan.test,index,scan.pos,at);
  cplace(c,scan.stop,at);cstore(c,c->ptr,result,address,at);cjump(c,scan.done,at);
  cplace(c,scan.done,at);return cload(c,c->ptr,result,at);
}
/* Byte-at-a-time loads stop at the first NUL without reading beyond the
   source object or crossing an inaccessible page after the terminator. */
static CV cstrlen(CL *c,CV source,SrcLoc at){
  CV index=ctmp(c,c->u64,at);
  cstore(c,c->u64,index,cint(c,c->u64,0,at),at);
  CB test=cblock(c),advance=cblock(c),done=cblock(c);
  cjump(c,test,at);cplace(c,test,at);
  CV pos=cload(c,c->u64,index,at);
  CV byte=cmemload(c,c->u8,source,pos,at);
  CV nul=cequal(c,c->u8,byte,cint(c,c->u8,0,at),at);
  cbranch(c,nul,done,advance,at);
  cbyte_advance(c,advance,test,index,pos,at);
  cplace(c,done,at);return cload(c,c->u64,index,at);
}
static CV cclear_padding(CL *c,const Expr *e){
  Type *t=e->of_type;SrcLoc l=e->loc;CV p=cexpr(c,e->a);
  if(e->pad_mask){
    const unsigned char *mask=(const unsigned char *)e->pad_mask;
    Type *byte=c->u8;
    if(e->real_raw){byte=fe_alloc(sizeof(*byte));*byte=*c->u8;byte->is_volatile=true;}
    for(size_t j=0;j<t->size;){
      if(mask[j]==255){++j;continue;}
      CV offset=cint(c,c->u64,j,l);
      if(mask[j]){
        CV keep=cint(c,byte,mask[j++],l);
        CV value=cbinary(c,X_AND,byte,cmemload(c,byte,p,offset,l),keep,l);
        cmemstore(c,byte,p,offset,value,l);
      }else{
        size_t end=j+1;
        while(end<t->size&&!mask[end])++end;
        CV zero=cint(c,byte,0,l);
        if(end-j>8){
          CB done=cblock(c);
          CV dst_p=cptroff(c,p,offset,l),len_v=cint(c,c->u64,end-j,l);
          cmemloop(c,dst_p,zero,len_v,true,false,e->real_raw,l,done);
          cplace(c,done,l);j=end;
        }else{
          for(;j<end;++j)cmemstore(c,byte,p,cint(c,c->u64,j,l),zero,l);
        }
      }
    }
    return 0;
  }
  /* AMD64 scalar integer/IEEE carriers put value bits at the low end.
     _Bool's 8-bit storage has no padding for GCC's builtin. */
  unsigned bits=t->kind==TY_PTR||fe_is_bool(t)?t->size*8:t->bits;
  if(bits>=t->size*8)return 0;
  Type *byte=c->u8;
  if(t->is_volatile){byte=fe_alloc(sizeof(*byte));*byte=*c->u8;byte->is_volatile=true;}
  unsigned j=bits/8;
  if(bits%8){
    CV offset=cint(c,c->u64,j++,l);
    CV keep=cint(c,byte,(1u<<(bits%8))-1,l);
    CV value=cbinary(c,X_AND,byte,cmemload(c,byte,p,offset,l),keep,l);
    cmemstore(c,byte,p,offset,value,l);
  }
  for(;j<t->size;j++)cmemstore(c,byte,p,cint(c,c->u64,j,l),cint(c,byte,0,l),l);
  return 0;
}
/* The runtime profile is deliberately separate from ordinary builtin name
   recognition. At this point the actual C arguments have each run once.
   Standard ELF symbols allow a freestanding client to supply one or all. */
static CV cmemory_runtime_symbol(CL *c,const MemBuiltinSpec *spec,const char *sym,CV a,CV b,CV n,SrcLoc at){
  unsigned argc=spec->counted?3:1;
  CirCall *call=cir_call_alloc(argc,0,true);
  call->args[0]=a;call->arg_types[0]=cir_type(c->ptr);
  if(argc==3){
    call->args[1]=b;call->arg_types[1]=cir_type(spec->byte_arg?c->sint:c->ptr);
    call->args[2]=n;call->arg_types[2]=cir_type(c->u64);
  }
  Type *ret=spec->result==MEM_RET_SIZE?c->u64:spec->result==MEM_RET_ORDER?c->sint:c->ptr;
  return ci(c,(CirInst){.op=CIR_CALL,.type=cir_type(ret),.loc=at,.sym=sym,.call=call});
}
static CV cmemory_runtime(CL *c,const MemBuiltinSpec *spec,CV a,CV b,CV n,SrcLoc at){
  return cmemory_runtime_symbol(c,spec,spec->standard_symbol,a,b,n,at);
}
static CV cmemory_native_runtime(CL *c,const MemBuiltinSpec *spec,CV a,CV b,CV n,SrcLoc at){
  return cmemory_runtime_symbol(c,spec,spec->native_symbol,a,b,n,at);
}
/* Scalar snapshot specialization for small overlapping memmove: the same
   semantic snapshot contract as CIR_COPY, with exact source-first loads and
   no direction branch. Bound the simultaneously live chunks. */
enum { CMEM_SNAPSHOT_MAX=32 };
static void cmemmove_snapshot(CL *c,CV dst,CV src,unsigned n,SrcLoc at){
  struct { unsigned off; Type *type; CV val; } snapshot[CMEM_SNAPSHOT_MAX/8+3];
  unsigned count=0;
  for(unsigned off=0;off<n;){
    unsigned width=air_small_fill_scalar_chunk(n-off);
    Type *type=fe_integer(width*8,true,3);type->align=1;
    snapshot[count].off=off;snapshot[count].type=type;
    snapshot[count++].val=cmemload(c,type,src,cint(c,c->u64,off,at),at);
    off+=width;
  }
  for(unsigned j=0;j<count;j++)
    cmemstore(c,snapshot[j].type,dst,cint(c,c->u64,snapshot[j].off,at),snapshot[j].val,at);
}
/* Byte truncation precedes replication; no value-producing C expression
   is evaluated again, including a volatile read or a call. Exact-width
   stores never touch bytes outside [dst,dst+n), regardless of alignment. */
static void cmemset_value(CL *c,CV dst,CV arg,Type *argtype,unsigned n,SrcLoc at){
  CV byte=ccast(c,argtype,arg,c->u8,at);
  CV pattern=cmem_repeat_word(c,byte,n>=2,at);
  for(unsigned off=0;off<n;){
    unsigned width=air_small_fill_scalar_chunk(n-off);
    Type *type=fe_integer(width*8,true,3);type->align=1;
    CV val=width==1?byte:width==8?pattern:ccast(c,c->u64,pattern,type,at);
    cmemstore(c,type,dst,cint(c,c->u64,off,at),val,at);off+=width;
  }
}
static CV cmemory_builtin(CL *c,const Expr *e){
  SrcLoc at=e->loc;
  const MemBuiltinSpec *spec=memory_builtin_spec((unsigned)e->integer);
  if(!spec)fe_error(at,"invalid memory builtin");
  CV a=cexpr(c,e->a);
  if(!spec->counted)return c->m->freestanding_memory?cmemory_runtime(c,spec,a,0,0,at):cstrlen(c,a,at);
  CV b=cexpr(c,e->b),n=cexpr(c,e->c);
  bool is_void=spec->result==MEM_RET_VOID, known=p_is_ice(e->c);
  uint64_t size=known?p_const(NULL,e->c):0;
  if(spec->kind==MEM_SEARCH){
    if(known&&!size)return ccast(c,c->u64,cint(c,c->u64,0,at),c->ptr,at);
    if(c->m->freestanding_memory)return cmemory_runtime(c,spec,a,b,n,at);
    return cmemsearch(c,a,ccast(c,e->b->type,b,c->u8,at),n,at);
  }
  if(known&&!size)return spec->result==MEM_RET_ORDER?cint(c,c->sint,0,at):is_void?0:a;
  if(spec->kind==MEM_COMPARE)return c->m->freestanding_memory?cmemory_runtime(c,spec,a,b,n,at):cmemcompare(c,a,b,n,at);
  if((c->m->memory_builtin_policy&CIR_MEMORY_FIXED_BUILTINS)&&known){
    if(spec->overlap==MEM_SNAPSHOT && size<=CMEM_SNAPSHOT_MAX){
      cmemmove_snapshot(c,a,b,(unsigned)size,at);return a;
    }
    if((spec->kind==MEM_FILL)&&size<=AIR_SMALL_FILL_MAX&&!p_is_ice(e->b)){
      cmemset_value(c,a,b,e->b->type,(unsigned)size,at);return is_void?0:a;
    }
    if((spec->overlap==MEM_DISJOINT)&&size>AIR_SMALL_COPY_MAX&&size<=2*AIR_SMALL_COPY_MAX){
      /* Explicit memcpy promises nonoverlap. Never use this sequential
         pair for memmove or for an arbitrary aggregate assignment. */
      unsigned first=AIR_SMALL_COPY_MAX;
      cmem_fixed_copy(c,a,b,first,at);
      CV offset=cint(c,c->u64,first,at),dst=cptroff(c,a,offset,at),src=cptroff(c,b,offset,at);
      cmem_fixed_copy(c,dst,src,(unsigned)size-first,at);return is_void?0:a;
    }
  }
  if((spec->overlap==MEM_DISJOINT)&&known&&size<=AIR_SMALL_COPY_MAX){
    cmem_fixed_copy(c,a,b,(unsigned)size,at);
    return is_void?0:a;
  }
  if((spec->kind==MEM_FILL)&&known&&size<=AIR_SMALL_FILL_MAX&&p_is_ice(e->b)){
    uint64_t pattern=air_small_fill_word(p_const(NULL,e->b));
    for(unsigned at_byte=0;at_byte<size;){
      unsigned chunk=air_small_fill_scalar_chunk((unsigned)size-at_byte);
      Type *word=fe_integer(chunk*8,true,3);word->align=1;
      CV off=cint(c,c->u64,at_byte,at),value=cint(c,word,pattern,at);
      cmemstore(c,word,a,off,value,at);at_byte+=chunk;
    }
    return is_void?0:a;
  }
  if(c->m->freestanding_memory&&!spec->inline_only)
    return cmemory_runtime(c,spec,a,b,n,at);
  bool private_runtime=(c->m->memory_builtin_policy&CIR_MEMORY_NATIVE_RUNTIME)&&
     spec->native_symbol&&
     c->fn&&!c->fn->type->ms_abi&&!c->fn->type->preserve_none;
  if(private_runtime&&known&&size>=AIR_MEM_BULK_RUNTIME_MIN){
    (void)cmemory_native_runtime(c,spec,a,b,n,at);return a;
  }
  CB done=cblock(c);
  if(private_runtime&&!known){
    CB invoke=cblock(c),inline_path=cblock(c);
    CV large=cbinary(c,X_GE,c->u64,n,cint(c,c->u64,AIR_MEM_BULK_RUNTIME_MIN,at),at);
    cbranch(c,large,invoke,inline_path,at);cplace(c,invoke,at);
    (void)cmemory_native_runtime(c,spec,a,b,n,at);
    cjump(c,done,at);cplace(c,inline_path,at);
  }
  if(spec->overlap==MEM_SNAPSHOT){
    CB forward=cblock(c),back=cblock(c);
    /* Compare integer address representations, not unrelated C pointers.
       The finite unsigned distance is only used when dst is above src. */
    CV dst=ccast(c,e->a->type,a,c->u64,at),src=ccast(c,e->b->type,b,c->u64,at);
    CV above=cbinary(c,X_GT,c->u64,dst,src,at);
    CV distance=cbinary(c,X_SUB,c->u64,dst,src,at);
    CV close=cbinary(c,X_LT,c->u64,distance,n,at);
    CV overlap=cbinary(c,X_AND,c->sint,above,close,at);
    cbranch(c,overlap,back,forward,at);cplace(c,back,at);
    cmemloop(c,a,b,n,false,true,false,at,done);cplace(c,forward,at);
    cmemloop(c,a,b,n,false,false,false,at,done);
  }else{
    bool set=spec->kind==MEM_FILL;
    if(set)b=ccast(c,e->b->type,b,c->u8,at);
    cmemloop(c,a,b,n,set,false,false,at,done);
  }
  cplace(c,done,at);
  return is_void?0:a;
}
