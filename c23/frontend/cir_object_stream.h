#ifndef AIR_C23_CIR_OBJECT_STREAM_H
#define AIR_C23_CIR_OBJECT_STREAM_H
#include "../../tools/assemblair/ias.h"
#include "fe.h"

/* Producer is an open_memstream. The parser sees only genuine metadata
   lines, not sentinels in user assembly. ftell accounts for stdio buffering. */
static inline size_t cir_object_pos(FILE *out){
  long at=ftell(out);
  if(at<0)fe_error((SrcLoc){0},"cannot position AIR object metadata");
  return (size_t)at;
}
static inline void cir_object_bytes(FILE *out,AirIasStream *s,
                                    const unsigned char *p,size_t n){
  if(n&&!air_ias_stream_bytes(s,cir_object_pos(out),p,n))
    fe_error((SrcLoc){0},"cannot buffer machine-code bytes");
}
#endif
