/* Native C closed GNU label shape, separate from generic raw assembly.
 * Call after air_valid(f); the optional destination map has nb entries.
 * A label is a zero-byte block-entry anchor and carries no value indices.
 * Attest every raw record exactly once. Never infer closure from its spelling. */
#pragma once
#include "ir.h"
#include <stdlib.h>
#include <string.h>

static inline int air_closed_elf_labels_after_valid(const AirFunction *f,unsigned *dest) {
  if(!f->is_aot||!f->nasms||!f->asms||f->nasms>f->nb)return 0;
  uint8_t small[256];
  uint8_t *seen=f->nasms<=sizeof small?small:calloc(f->nasms,1);
  if(!seen)return 0;
  if(seen==small)memset(seen,0,f->nasms);
  unsigned labels=0;int ok=0;
  for(unsigned k=0;k<f->nb;k++){
    const AirBlock *b=&f->block[k];
    for(unsigned i=b->start;i<b->end;i++){
      const AirValue *v=&f->v[i];
      if(v->op!=AIR_RAW_ASM)continue;
      if(i!=b->start||(unsigned)v->aux>=f->nasms||seen[v->aux])goto done;
      const AirRawAsm *m=&f->asms[v->aux];
      if((v->imm!=AIR_X64_CLOSED_LABEL_MARK&&v->imm!=AIR_X64_CLOSED_GRAPH_LABEL_MARK)||
         !air_x64_elf_label(m)||m->reloc_start!=(unsigned)v->aux||m->contract||
         m->memory||m->flags_read||m->flags_written||m->gpr_inputs||m->gpr_outputs||
         m->gpr_clobbers||m->fpr_clobbers||m->gpr_pinned||m->fpr_pinned)goto done;
      seen[v->aux]=1;++labels;if(dest)dest[k]=1;
    }
  }
  ok=labels==f->nasms;
done:
  if(seen!=small)free(seen);
  return ok;
}
