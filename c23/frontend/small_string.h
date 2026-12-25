#ifndef AIR_C23_SMALL_STRING_H
#define AIR_C23_SMALL_STRING_H
#include "fe.h"
#include <stdlib.h>
#include <string.h>

/* Three words, 24 bytes on LP64/LLP64. No self-pointer: short strings can
 * safely be relocated by value. The long arm owns a unique heap buffer.
 * Do not duplicate its ownership with struct assignment; use ss_move.
 * The first byte is the tag in BOTH layouts. Encode capacity explicitly
 * in little-endian bytes (not host bitfields or pointer tagging). */
enum { SS_INLINE = 3 * sizeof(size_t) - 2 };
typedef union {
  struct { unsigned char tag; char bytes[SS_INLINE + 1]; } small;
  struct { unsigned char tagged_capacity[sizeof(size_t)]; size_t len; char *ptr; } large;
} SmallString;
_Static_assert(sizeof(SmallString)==3*sizeof(size_t),"small string must occupy three words");

static inline bool ss_long(const SmallString *s) {
  return (*(const unsigned char *)s & 1) != 0;
}
static inline size_t ss_size(const SmallString *s) {
  return ss_long(s) ? s->large.len : s->small.tag >> 1;
}
static inline const char *ss_data(const SmallString *s) {
  return ss_long(s) ? s->large.ptr : s->small.bytes;
}
static inline size_t ss_capacity(const SmallString *s) {
  if (!ss_long(s)) return SS_INLINE;
  size_t bits=0;
  for (size_t i=sizeof(size_t); i; --i)
    bits=(bits<<8)|s->large.tagged_capacity[i-1];
  return bits>>1;
}
static inline void ss_set_capacity(SmallString *s,size_t cap) {
  size_t bits=(cap<<1)|1;
  for (size_t i=0; i<sizeof(size_t); ++i) {
    s->large.tagged_capacity[i]=(unsigned char)bits; bits>>=8;
  }
}
static inline void ss_reserve(SmallString *s,size_t need) {
  size_t cap=ss_capacity(s);
  if (need<=cap) return;
  if (need>SIZE_MAX/2) fe_error((SrcLoc){0},"string too large");
  size_t grown=cap>SIZE_MAX/4 ? SIZE_MAX/2 : cap*2;
  if (grown<need) grown=need;
  bool was_long=ss_long(s);
  size_t len=ss_size(s);
  char *p=was_long ? realloc(s->large.ptr,grown+1) : malloc(grown+1);
  if (!p) fe_error((SrcLoc){0},"out of memory");
  if (!was_long) memcpy(p,s->small.bytes,len+1);
  s->large.ptr=p; s->large.len=len; ss_set_capacity(s,grown);
}
/* Returns writable storage for all n bytes plus terminator. Callers must
 * initialize newly exposed bytes before reading the string. */
static inline char *ss_resize(SmallString *s,size_t n) {
  ss_reserve(s,n);
  char *p;
  if (ss_long(s)) { s->large.len=n; p=s->large.ptr; }
  else { s->small.tag=(unsigned char)(n<<1); p=s->small.bytes; }
  p[n]=0; return p;
}
/* Source must not alias this string (reserve may relocate it). */
static inline void ss_append(SmallString *s,const char *p,size_t n) {
  size_t len=ss_size(s);
  if (n>SIZE_MAX-len) fe_error((SrcLoc){0},"string too large");
  char *dest=ss_resize(s,len+n);
  memcpy(dest+len,p,n);
}
static inline void ss_clear(SmallString *s) {
  if (ss_long(s)) free(s->large.ptr);
  *s=(SmallString){0};
}
/* Explicit deep copy or ownership transfer into an empty destination. */
static inline void ss_copy(SmallString *dst,const SmallString *src) {
  ss_append(dst,ss_data(src),ss_size(src));
}
static inline void ss_move(SmallString *dst,SmallString *src) {
  *dst=*src; *src=(SmallString){0};
}
/* Escape into the frontend's existing TU-lifetime string ownership.
 * Long data transfers without a second copy, short data must be copied. */
static inline char *ss_take(SmallString *s) {
  char *p=ss_long(s) ? s->large.ptr : fe_copy(s->small.bytes,ss_size(s));
  *s=(SmallString){0}; return p;
}
#endif
