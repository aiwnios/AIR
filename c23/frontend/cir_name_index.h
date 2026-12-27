#ifndef AIR_C23_CIR_NAME_INDEX_H
#define AIR_C23_CIR_NAME_INDEX_H
#include "cir.h"

static inline uint64_t cir_name_hash(const char *s){
  uint64_t h=UINT64_C(14695981039346656037);
  for(const unsigned char *p=(const unsigned char *)s;*p;p++)
    h=(h^*p)*UINT64_C(1099511628211);
  return h;
}
/* Tables are caller-owned, power-of-two, at most half full, with -1 empty
 * slots and no deletions. The low hash bits are identical on 32/64-bit hosts. */
static inline void cir_name_index_insert(int *table,size_t cap,const char *name,int index){
  size_t h=(size_t)cir_name_hash(name)&(cap-1u);
  while(table[h]>=0)h=(h+1u)&(cap-1u);
  table[h]=index;
}
static inline int cir_name_index_lookup(const CirModule *m,const int *table,size_t cap,const char *name){
  if(!name)return -1;
  size_t h=(size_t)cir_name_hash(name)&(cap-1u);
  while(table[h]>=0){
    int idx=table[h];
    if(!strcmp(m->fns[idx]->name,name))return idx;
    h=(h+1u)&(cap-1u);
  }
  return -1;
}
#endif
