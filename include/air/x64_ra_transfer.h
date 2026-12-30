/* Resolve a simultaneous machine-location assignment, not a series of
 * typed source-variable writes. Ranges have already been assigned. Slots
 * denote private full-width scalar words; XMM indices are a separate file.
 * A caller may use part of an immutable checked program to encode moves,
 * but it cannot add an implicit clobber to it. */
#pragma once
#include <stdint.h>
#include <string.h>

enum { X64_RA_EDGE_MAX = 96, X64_RA_EDGE_STEPS = 2*X64_RA_EDGE_MAX };
typedef enum { X64_RA_GPR, X64_RA_XMM, X64_RA_SLOT, X64_RA_CONST } X64RaPlaceKind;
typedef struct { uint8_t kind; uint64_t id; uint8_t width; } X64RaPlace;
typedef struct { X64RaPlace dst,src; } X64RaCopy;
typedef struct { unsigned n; X64RaCopy step[X64_RA_EDGE_STEPS]; } X64RaProgram;

static inline int x64ra_place_eq(X64RaPlace a,X64RaPlace b) {
  return a.kind==b.kind && a.id==b.id;
}
static inline int x64ra_place_valid(X64RaPlace p) {
  return (p.kind<=X64_RA_XMM && p.id<16u) || p.kind==X64_RA_SLOT || p.kind==X64_RA_CONST;
}
/* Inputs are the *live* successor demands. A dead assignment is not an
 * input to this routine. One scratch GPR breaks scalar cycles and one
 * reserved vector XMM/YMM/ZMM breaks 16/32/64-byte vector cycles.
 * The encoder uses a DIFFERENT reserved temporary for memory-to-memory. */
static inline int x64ra_parallel_ex(const X64RaCopy *d,unsigned n,X64RaPlace scratch,
                                    X64RaPlace vscratch,X64RaProgram *out) {
  int has_vec=vscratch.kind==X64_RA_XMM && vscratch.id<16u;
  if(n>X64_RA_EDGE_MAX || !out || scratch.kind!=X64_RA_GPR || scratch.id>=16) return 0;
  X64RaCopy work[X64_RA_EDGE_MAX];
  unsigned k=0;
  out->n=0;
  for(unsigned i=0;i<n;i++) {
    if(!x64ra_place_valid(d[i].src)||!x64ra_place_valid(d[i].dst)||
       d[i].dst.kind==X64_RA_CONST||x64ra_place_eq(d[i].src,scratch)||
       x64ra_place_eq(d[i].dst,scratch)||
       (has_vec&&(x64ra_place_eq(d[i].src,vscratch)||x64ra_place_eq(d[i].dst,vscratch))))return 0;
    for(unsigned j=0;j<i;j++)if(x64ra_place_eq(d[i].dst,d[j].dst))return 0;
    if(!x64ra_place_eq(d[i].dst,d[i].src)) work[k++]=d[i];
  }
  while(k) {
    unsigned i=0;
    for(;i<k;i++) {
      unsigned j=0;while(j<k && !x64ra_place_eq(work[i].dst,work[j].src))++j;
      if(j==k)break;
    }
    if(out->n==X64_RA_EDGE_STEPS)return 0;
    if(i<k) {
      out->step[out->n++]=work[i];work[i]=work[--k];
    } else {
      X64RaPlace tmp=work[0].dst;
      unsigned w=tmp.width?tmp.width:work[0].src.width;
      X64RaPlace scr=scratch;
      if(w){if(!has_vec)return 0;scr=(X64RaPlace){vscratch.kind,vscratch.id,(uint8_t)w};}
      out->step[out->n++]=(X64RaCopy){scr,tmp};
      for(i=0;i<k;i++) if(x64ra_place_eq(work[i].src,tmp)) work[i].src=scr;
    }
  }
  return 1;
}
static inline int x64ra_parallel(const X64RaCopy *d,unsigned n,X64RaPlace scratch,
                                 X64RaProgram *out) {
  return x64ra_parallel_ex(d,n,scratch,(X64RaPlace){X64_RA_CONST,0,0},out);
}
/* Trace a demanded post-state location back to its input token; independent
 * of the forward copy-ordering implementation. */
static inline X64RaPlace x64ra_token(const X64RaProgram *p,X64RaPlace token) {
  for(unsigned j=p->n;j--;)if(x64ra_place_eq(token,p->step[j].dst))token=p->step[j].src;
  return token;
}
/* Independent backwards value check: the final token at each demanded
 * location must trace to its required entry token. Include unchanged live-
 * through destinations as identity demands. No simulated full machine array. */
static inline int x64ra_check_program_ex(const X64RaCopy *contract,unsigned n,
                                         const X64RaProgram *p,X64RaPlace scratch,
                                         X64RaPlace vscratch) {
  int has_vec=vscratch.kind==X64_RA_XMM && vscratch.id<16u;
  if(!p||n>X64_RA_EDGE_MAX||p->n>X64_RA_EDGE_STEPS)return 0;
  for(unsigned j=0;j<p->n;j++) {
    X64RaCopy c=p->step[j];
    if(!x64ra_place_valid(c.src)||!x64ra_place_valid(c.dst)||c.dst.kind==X64_RA_CONST)return 0;
    int legal=x64ra_place_eq(c.dst,scratch)||(has_vec&&x64ra_place_eq(c.dst,vscratch));
    for(unsigned i=0;!legal&&i<n;i++)legal=x64ra_place_eq(contract[i].dst,c.dst);
    if(!legal)return 0;
  }
  for(unsigned i=0;i<n;i++) {
    X64RaPlace token=x64ra_token(p,contract[i].dst);
    if(!x64ra_place_eq(token,contract[i].src))return 0;
  }
  return 1;
}
static inline int x64ra_check_program(const X64RaCopy *contract,unsigned n,
                                      const X64RaProgram *p,X64RaPlace scratch) {
  return x64ra_check_program_ex(contract,n,p,scratch,(X64RaPlace){X64_RA_CONST,0,0});
}
