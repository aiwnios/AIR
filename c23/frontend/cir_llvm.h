#ifndef AIR_C23_CIR_LLVM_H
#define AIR_C23_CIR_LLVM_H
#include "cir.h"

/* Build a complete textual LLVM module via CIR -> AIR -> common LLVM.
 * NULL is success; caller owns the returned buffer. On failure neither
 * output is modified, and no partial module can be published. */
const char *cir_emit_air_llvm_str(char **out,size_t *out_len,const CirModule *m);

/* Copy actual external prototypes while the C declaration graph is present.
 * Unsupported prototypes can remain recorded, but must not be emitted. */
void cir_llvm_collect_prototypes(CirModule *m,const Var *globals,bool hosted);

/* Implementation hooks shared by the function and global emitters. */
typedef bool (*CirLLVMResolveLabel)(void *ctx,const char *label,char *fn,size_t cap,unsigned *block);
const char *cir_llvm_globals(FILE *out,const CirModule *m,CirLLVMResolveLabel label,void *ctx);
void cir_llvm_print_symbol(FILE *out,const char *name);
bool cir_llvm_function_name(const CirModule *m,const char *name);
#endif
