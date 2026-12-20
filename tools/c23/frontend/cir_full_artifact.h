#ifndef AIR_C23_CIR_FULL_ARTIFACT_H
#define AIR_C23_CIR_FULL_ARTIFACT_H
#include "cir.h"

#define CIR_FULL_ARTIFACT_MAX (8u*1024u*1024u)
typedef struct { CirModule module; void *storage; } CirFullArtifact;
/* Private, little-endian v1 raw-CIR payload for the Linux/x86-64 SysV LP64
 * frontend, not LLVM bitcode or GCC GIMPLE. Inputs not representable in v1
 * are refused as a WHOLE. Returns NULL on success or a static error message.
 * Nothing is written for unsupported CIR; I/O failures may leave partial data.
 * Reading is bounded, consumes exactly one artifact and does not borrow src.
 * Pass the immutable module to cir_full_merge; keep it alive through codegen. */
const char *cir_full_artifact_write(FILE *dst,const CirModule *m);
const char *cir_full_artifact_read(const void *src,size_t bytes,CirFullArtifact *out);
void cir_full_artifact_dispose(CirFullArtifact *unit);
#endif
