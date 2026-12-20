#ifndef AIR_C23_CIR_LLVM_H
#define AIR_C23_CIR_LLVM_H
#include "cir.h"

/* Emit textual LLVM IR from a lowered hosted x86-64 SysV CIR module.
 * NULL is success; diagnostic text lasts until the next call on this thread.
 * On failure discard the (possibly partial) output, never assemble it. */
const char *cir_emit_llvm(FILE *out,const CirModule *m);

/* Copy actual external prototypes while the C declaration graph is present.
 * Unsupported prototypes can remain recorded, but must not be emitted. */
void cir_llvm_collect_prototypes(CirModule *m,const Var *globals);

/* Implementation hooks shared by the function and global emitters. */
const char *cir_llvm_globals(FILE *out,const CirModule *m);
void cir_llvm_print_symbol(FILE *out,const char *name);
bool cir_llvm_function_name(const CirModule *m,const char *name);
#endif
