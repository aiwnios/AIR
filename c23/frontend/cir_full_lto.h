#ifndef AIR_C23_CIR_FULL_LTO_H
#define AIR_C23_CIR_FULL_LTO_H
#include "cir.h"

/* Combine separately lowered, verified translation units into one codegen
 * module. NULL means success. On refusal neither inputs nor *out are changed.
 * The output owns its modified records; read-only input strings, switch and
 * call payloads, and data images are borrowed for the compiler invocation.
 * prevails may return true ONLY for an unambiguously resolved non-interposable
 * definition which is not subject to wrapping, override, archive selection,
 * linker scripts, or instrumentation. NULL disables public call substitution.
 * This API neither selects archive members nor interprets linker options. */
const char *cir_full_merge(CirModule *out,CirModule *const *units,size_t count,
                          bool (*prevails)(const char *,void *),void *ctx,
                          size_t *inlined);
#endif
