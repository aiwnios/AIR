#ifndef AIR_CLEAN_STDARG_H
#define AIR_CLEAN_STDARG_H

/* Canonical cursor types come from the compiler. SysV AMD64 uses the
   same typed builtins for every output backend. The RISC compatibility
   recipes remain until those native targets gain semantic va_arg lowering. */
typedef __builtin_va_list va_list;
typedef va_list __gnuc_va_list;
#define __GNUC_VA_LIST 1

#if defined(__aarch64__) || (defined(__riscv) && __riscv_xlen == 64)

/* RISC va_list has a different object shape and its direct va_arg builtin
   is not yet a supported lowering. Keep the existing native ABI recipes. */
void __air_va_start(void *);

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
    /* AAPCS64 va_arg, general-register save area.  __gr_offs counts up
       from a negative byte offset to zero.  Once a value cannot fit, that
       bank is exhausted for *subsequent* arguments as well. */
    int off = c->__gr_offs;
    if (off < 0) {
      if (align > 8) off = (off + 15) & -16;
      int next = off + (int)((size + 7) & ~7ul);
      c->__gr_offs = next;
      if (next <= 0) return (char *)c->__gr_top + off;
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
/* SysV AMD64: one semantic CIR operation, including native preprocessing
   into a reusable .i file. The target capability is checked by the
   compiler; including this header alone does not enable another ABI. */
#if __STDC_VERSION__ >= 202311L
#define __STDC_VERSION_STDARG_H__ 202311L
#define va_start(...) __builtin_c23_va_start(__VA_ARGS__)
#else
#define va_start(list,last) __builtin_va_start((list),last)
#endif
#define va_arg(list,type) __builtin_va_arg((list),type)
#define va_copy(dst,src) __builtin_va_copy((dst),(src))
#define __va_copy(dst,src) __builtin_va_copy((dst),(src))
#define va_end(list) __builtin_va_end((list))
#endif

#endif
