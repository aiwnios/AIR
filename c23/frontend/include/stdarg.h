#ifndef AIR_CLEAN_STDARG_H
#define AIR_CLEAN_STDARG_H

/* Use the compiler's canonical cursor for each target ABI.  The va_arg
   implementations below only use ordinary C over the va_list object; the
   backend supplies the initial register save area in a variadic prologue. */
typedef __builtin_va_list va_list;
typedef va_list __gnuc_va_list;
#define __GNUC_VA_LIST 1

void __air_va_start(void *);
void __air_va_end(void *);
void __air_va_copy(void *,const void *);

#if defined(__aarch64__) || (defined(__riscv) && __riscv_xlen == 64)

#if defined(__aarch64__)
/* AAPCS64 __va_list: stack, gr_top, vr_top, gr_offs, vr_offs. */
typedef struct {
  void *__stack;
  void *__gr_top;
  void *__vr_top;
  int __gr_offs;
  int __vr_offs;
} __air_va_state;
static inline void *__air_va_take(__air_va_state *c,unsigned long size,unsigned long align,int cls) {
  if (cls == 0 || cls >= 4) {
    /* Integer/pointer, or a 128-bit integer in an aligned register pair. */
    unsigned need = cls >= 4 ? 16u : 8u;
    if (need == 16u && ((-c->__gr_offs / 8) & 1)) c->__gr_offs -= 8;
    if (c->__gr_offs + (int)need <= 0) {
      void *p = (char *)c->__gr_top + c->__gr_offs;
      c->__gr_offs += (int)need;
      return p;
    }
  } else if (cls == 1) {
    /* float/double in a q register, 16-byte slots. */
    if (c->__vr_offs < 0) {
      void *p = (char *)c->__vr_top + c->__vr_offs;
      c->__vr_offs += 16;
      return p;
    }
  }
  char *p = (char *)c->__stack;
  if (align > 8) p = (char *)(((unsigned long)p + align - 1) & ~(align - 1));
  c->__stack = p + ((size + 7) & ~7ul);
  return p;
}
#define va_arg(list,type) (*(type *)__air_va_take((__air_va_state *)&(list), \
  sizeof(type),_Alignof(type),__builtin_air_va_kind(type)))
#else
/* LP64D: va_list is a pointer into the integer save area, which is
   contiguous with the incoming stack arguments. */
static inline void *__air_va_take(void **pp,unsigned long size,unsigned long align) {
  char *p = (char *)*pp;
  if (align > 8) p = (char *)(((unsigned long)p + align - 1) & ~(align - 1));
  *pp = p + ((size + 7) & ~7ul);
  return p;
}
#define va_arg(list,type) (*(type *)__air_va_take((void **)&(list),sizeof(type),_Alignof(type)))
#endif
#define va_start(list,...) __air_va_start(&(list))
#define va_end(list) ((void)0)
#define va_copy(dst,src) ((dst) = (src))
#define __va_copy(dst,src) ((dst) = (src))
#if __STDC_VERSION__ >= 202311L
#define __STDC_VERSION_STDARG_H__ 202311L
#endif

#else
/* SysV AMD64 */
typedef __typeof__((*(va_list *)0)[0]) __air_va_cursor;
typedef va_list __gnuc_va_list;
#define __GNUC_VA_LIST 1

void __air_va_start(void *);
void __air_va_end(void *);
void __air_va_copy(void *,const void *);

#if __STDC_VERSION__ >= 202311L
#define __STDC_VERSION_STDARG_H__ 202311L
#define va_start(...) __builtin_c23_va_start(__VA_ARGS__)
#else
#define va_start(list, last) __air_va_start(list)
#endif
#define va_end(list) __air_va_end(list)
#define va_copy(dst, src) __air_va_copy(dst, src)
#define __va_copy(dst, src) __air_va_copy(dst, src)

#if __has_builtin(__builtin_air_llvm_va_arg)
#define va_arg(list,type) __builtin_air_llvm_va_arg((list),type)
#else
/* SysV AMD64: six 8-byte integer slots followed by eight 16-byte SSE
   slots. Long double and exhausted register classes are stack values. */
static inline void *__air_va_take(__air_va_cursor *c,int cls,
                                  unsigned long size,unsigned long align,void *scratch) {
  unsigned long offset;
  if (cls == 3) return scratch; /* GNU empty aggregates occupy no ABI slots. */
  if (cls == 0 && c->gp_offset < 48) {
    offset=c->gp_offset;
    c->gp_offset+=8;
    return (unsigned char *)c->reg_save_area+offset;
  }
  if (cls == 1 && c->fp_offset < 176) {
    offset=c->fp_offset;
    c->fp_offset+=16;
    return (unsigned char *)c->reg_save_area+offset;
  }
  if (cls >= 4) {
    unsigned code=cls-4, first=code&3, second=code>>2;
    unsigned gp=(first==1)+(second==1), sse=(first==2)+(second==2);
    /* If either register bank is exhausted, the whole argument must
       come from overflow_arg_area and neither register cursor advances. */
    if(c->gp_offset+8*gp<=48 && c->fp_offset+16*sse<=176) {
      unsigned char *dst=scratch;
      for(unsigned j=0;j<2&&j*8<size;j++){
        unsigned part=(code>>(2*j))&3, n=(size-j*8)>8?8:(size-j*8);
        const unsigned char *src;
        if(part==1){src=(unsigned char *)c->reg_save_area+c->gp_offset;c->gp_offset+=8;}
        else if(part==2){src=(unsigned char *)c->reg_save_area+c->fp_offset;c->fp_offset+=16;}
        else continue;
        for(unsigned k=0;k<n;k++)dst[j*8+k]=src[k];
      }
      return scratch;
    }
  }
  unsigned long pos=(unsigned long)c->overflow_arg_area;
  if (align > 8) pos=(pos+15UL)&~15UL;
  c->overflow_arg_area=(unsigned char *)((pos+size+7UL)&~7UL);
  return (void *)pos;
}
#define va_arg(list,type) (*(type *)__air_va_take((list), \
   __builtin_air_va_kind(type), sizeof(type), _Alignof(type), &(__typeof_unqual__(type)){}))
#endif
#endif

#endif
