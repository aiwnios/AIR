#include <stddef.h>

void copy8(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy16(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<16;++i){d[i]=s[i];}
  return;
}
void copy_overlap(unsigned char *d,const unsigned char *s){
  for(int i=0;i<16;++i)d[i]=s[i];
}
/* Restrict on the prior declaration cannot justify disjoint accesses:
   the definition's ordinary pointer parameters permit overlap. */
void copy_proto_only(unsigned char *restrict d,const unsigned char *restrict s);
void copy_proto_only(unsigned char *d,const unsigned char *s){
  for(int i=0;i<16;++i)d[i]=s[i];
}
void copy_one_restrict(unsigned char *d,const unsigned char *restrict s){
  for(int i=0;i<16;++i)d[i]=s[i];
}
void copy_dynamic(unsigned char *restrict d,const unsigned char *restrict s,int n){
  for(int i=0;i<n;++i)d[i]=s[i];
}
void copy_zero(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<0;++i)d[i]=s[i];
}
void copy_partial(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<15;++i)d[i]=s[i];
}
void copy_large(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<128;++i)d[i]=s[i];
}
void copy_vread(unsigned char *restrict d,const volatile unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy_vwrite(volatile unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy_aread(unsigned char *restrict d,const _Atomic unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy_awrite(_Atomic unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy_shifted(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i]=s[i+1];
}
void copy_same_base(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=0;i<8;++i)d[i+1]=d[i];
}
void copy_params_array(unsigned char d[restrict static 8],
                       const unsigned char s[restrict static 8]){
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy_before(unsigned char *restrict d,const unsigned char *restrict s){
  ++d;
  for(int i=0;i<8;++i)d[i]=s[i];
}
void copy_backwards(unsigned char *restrict d,const unsigned char *restrict s){
  for(int i=7;i>=0;--i)d[i]=s[i];
}
