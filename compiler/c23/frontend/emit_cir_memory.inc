/* Explicit memcpy/memmove/memset/memcmp/memchr builtins never depend on libc,
   including in freestanding translation units. Dynamic bulk copy/set uses
   exact 8-byte chunks at unaligned AMD64 addresses and then byte tails. */
#include "memory_builtin.h"
static CV cmemload(CL *c,Type *t,CV base,CV offset,SrcLoc at){
  CV p=cptroff(c,base,offset,at);
  return cload(c,t,p,at);
}
static void cmemstore(CL *c,Type *t,CV base,CV offset,CV value,SrcLoc at){
  CV p=cptroff(c,base,offset,at);cstore(c,t,p,value,at);
}
static void cmemloop(CL *c,CV dst,CV other,CV n,bool set,bool backward,bool vol,SrcLoc at,CB done){
  CV left=ctmp(c,c->u64,at);
  cstore(c,c->u64,left,n,at);
  Type *word=fe_integer(64,true,4);word->align=1;
  CV repeated=0;
  if(set){
    CV b=ccast(c,c->u8,other,c->u64,at);
    CV replicate=cint(c,c->u64,UINT64_C(0x0101010101010101),at);
    repeated=cbinary(c,X_MUL,c->u64,b,replicate,at);
  }
  CB tests[]={cblock(c),cblock(c)},bodies[]={cblock(c),cblock(c)};
  cjump(c,tests[0],at);
  for(unsigned pass=0;pass<2;pass++){
    Type *t=pass?c->u8:word;
    if(vol){Type *q=fe_alloc(sizeof(*q));*q=*t;q->is_volatile=true;t=q;}
    cplace(c,tests[pass],at);
    CV left_now=cload(c,c->u64,left,at),stride=cint(c,c->u64,t->size,at);
    CV remains=cbinary(c,X_GE,c->u64,left_now,stride,at);
    cbranch(c,remains,bodies[pass],pass?done:tests[1],at);
    cplace(c,bodies[pass],at);
    CV after=cbinary(c,X_SUB,c->u64,left_now,stride,at);
    CV offset=backward?after:cbinary(c,X_SUB,c->u64,n,left_now,at);
    CV value=set?(pass?other:repeated):cmemload(c,t,other,offset,at);
    cmemstore(c,t,dst,offset,value,at);
    cstore(c,c->u64,left,after,at);cjump(c,tests[pass],at);
  }
}
static CV cmemcompare(CL *c,CV a,CV b,CV n,SrcLoc at){
  CV index=ctmp(c,c->u64,at),result=ctmp(c,c->sint,at);
  CV zero=cint(c,c->u64,0,at),zero_result=cint(c,c->sint,0,at);
  cstore(c,c->u64,index,zero,at);cstore(c,c->sint,result,zero_result,at);
  CB test=cblock(c),body=cblock(c),advance=cblock(c),diff=cblock(c),done=cblock(c);
  cjump(c,test,at);cplace(c,test,at);
  CV pos=cload(c,c->u64,index,at),remains=cbinary(c,X_LT,c->u64,pos,n,at);
  cbranch(c,remains,body,done,at);cplace(c,body,at);
  CV left=cmemload(c,c->u8,a,pos,at),right=cmemload(c,c->u8,b,pos,at);
  CV equal=cequal(c,c->u8,left,right,at);
  cbranch(c,equal,advance,diff,at);cplace(c,advance,at);
  CV one=cint(c,c->u64,1,at),next=cbinary(c,X_ADD,c->u64,pos,one,at);
  cstore(c,c->u64,index,next,at);cjump(c,test,at);
  cplace(c,diff,at);
  CV x=ccast(c,c->u8,left,c->sint,at),y=ccast(c,c->u8,right,c->sint,at);
  CV d=cbinary(c,X_SUB,c->sint,x,y,at);
  cstore(c,c->sint,result,d,at);cjump(c,done,at);cplace(c,done,at);
  return cload(c,c->sint,result,at);
}
/* Match memchr's sequential, first-match access semantics. A wide load
   here could read past a match into a different object or a guard page. */
static CV cmemsearch(CL *c,CV source,CV needle,CV n,SrcLoc at){
  CV index=ctmp(c,c->u64,at),result=ctmp(c,c->ptr,at);
  CV zero=cint(c,c->u64,0,at);
  cstore(c,c->u64,index,zero,at);
  cstore(c,c->ptr,result,ccast(c,c->u64,zero,c->ptr,at),at);
  CB test=cblock(c),body=cblock(c),advance=cblock(c),found=cblock(c),done=cblock(c);
  cjump(c,test,at);cplace(c,test,at);
  CV pos=cload(c,c->u64,index,at),remains=cbinary(c,X_LT,c->u64,pos,n,at);
  cbranch(c,remains,body,done,at);cplace(c,body,at);
  CV address=cptroff(c,source,pos,at),byte=cload(c,c->u8,address,at);
  cbranch(c,cequal(c,c->u8,byte,needle,at),found,advance,at);
  cplace(c,advance,at);
  CV next=cbinary(c,X_ADD,c->u64,pos,cint(c,c->u64,1,at),at);
  cstore(c,c->u64,index,next,at);cjump(c,test,at);
  cplace(c,found,at);cstore(c,c->ptr,result,address,at);cjump(c,done,at);
  cplace(c,done,at);return cload(c,c->ptr,result,at);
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
  cplace(c,advance,at);
  CV next=cbinary(c,X_ADD,c->u64,pos,cint(c,c->u64,1,at),at);
  cstore(c,c->u64,index,next,at);cjump(c,test,at);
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
          cmemloop(c,cptroff(c,p,offset,l),zero,cint(c,c->u64,end-j,l),true,false,e->real_raw,l,done);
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
static CV cmemory_builtin(CL *c,const Expr *e){
  SrcLoc at=e->loc;unsigned op=(unsigned)e->integer;
  CV a=cexpr(c,e->a);
  if(op==BM_STRLEN)return cstrlen(c,a,at);
  CV b=cexpr(c,e->b),n=cexpr(c,e->c);
  bool is_void=e->type->kind==TY_VOID, known=p_is_ice(e->c);
  uint64_t size=known?p_const(NULL,e->c):0;
  if(op==BM_CHR){
    if(known&&!size)return ccast(c,c->u64,cint(c,c->u64,0,at),c->ptr,at);
    return cmemsearch(c,a,ccast(c,e->b->type,b,c->u8,at),n,at);
  }
  if(known&&!size)return op==BM_CMP?cint(c,c->sint,0,at):is_void?0:a;
  if(op==BM_CMP)return cmemcompare(c,a,b,n,at);
  if((op==BM_COPY||op==BM_COPY_INLINE)&&known&&size<=AIR_SMALL_COPY_MAX){
    CirType bytes={.kind=CIR_AGG,.size=(unsigned)size,.align=1};
    ci(c,(CirInst){.op=CIR_COPY,.type=bytes,.a=a,.b=b,.loc=at});
    return is_void?0:a;
  }
  if((op==BM_SET||op==BM_SET_INLINE)&&known&&size<=AIR_SMALL_FILL_MAX&&p_is_ice(e->b)){
    uint64_t pattern=air_small_fill_word(p_const(NULL,e->b));
    for(unsigned at_byte=0;at_byte<size;){
      unsigned chunk=air_small_fill_scalar_chunk((unsigned)size-at_byte);
      Type *word=fe_integer(chunk*8,true,3);word->align=1;
      CV off=cint(c,c->u64,at_byte,at),value=cint(c,word,pattern,at);
      cmemstore(c,word,a,off,value,at);at_byte+=chunk;
    }
    return is_void?0:a;
  }
  CB done=cblock(c);
  if(op==BM_MOVE){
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
    bool set=op==BM_SET||op==BM_SET_INLINE;
    if(set)b=ccast(c,e->b->type,b,c->u8,at);
    cmemloop(c,a,b,n,set,false,false,at,done);
  }
  cplace(c,done,at);
  return is_void?0:a;
}
