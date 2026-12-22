#ifndef AIR_C23_CIR_FULL_ARTIFACT_H
#define AIR_C23_CIR_FULL_ARTIFACT_H
#include "cir.h"

#define CIR_FULL_ARTIFACT_MAX (8u*1024u*1024u)
typedef struct { CirModule module; void *storage; } CirFullArtifact;
/* Private, little-endian raw-CIR payload for the Linux/x86-64 SysV LP64
 * frontend, not LLVM bitcode or GCC GIMPLE. v1 encodes single-block scalar
 * functions; v2 adds validated direct CFG edges, up to 256 blocks and 8192
 * instructions / value IDs per function; v3 adds fixed SysV indirect calls
 * and small, unqualified aggregate memory copies (up to 128 bytes).
 * A writer emits the oldest supported version for the module. Unsupported
 * input is refused as a WHOLE. NULL means success; error messages remain
 * valid until the next artifact operation in the current thread.
 * Nothing is written for unsupported CIR; I/O failures may leave partial data.
 * Reading is bounded, consumes exactly one artifact and does not borrow src.
 * Pass the immutable module to cir_full_merge; keep it alive through codegen. */
const char *cir_full_artifact_write(FILE *dst,const CirModule *m);
const char *cir_full_artifact_read(const void *src,size_t bytes,CirFullArtifact *out);
void cir_full_artifact_dispose(CirFullArtifact *unit);
#endif
