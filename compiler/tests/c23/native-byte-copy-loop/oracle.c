#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void copy8(unsigned char *, const unsigned char *);
void copy16(unsigned char *, const unsigned char *);
void copy_overlap(unsigned char *, const unsigned char *);
void copy_proto_only(unsigned char *, const unsigned char *);
void copy_zero(unsigned char *, const unsigned char *);
void copy_dynamic(unsigned char *, const unsigned char *, int);
void copy_vread(unsigned char *, const volatile unsigned char *);
void copy_awrite(_Atomic unsigned char *, const unsigned char *);

static unsigned char expected(size_t k){
  return (unsigned char)(k*101+(k>>3)*37+19);
}
int main(void){
  size_t page=(size_t)sysconf(_SC_PAGESIZE);
  unsigned char *map=mmap(NULL,6*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(map==MAP_FAILED||mprotect(map+page,page,PROT_READ|PROT_WRITE)||
     mprotect(map+4*page,page,PROT_READ|PROT_WRITE))return 1;
  unsigned char *src=map+page,*dst=map+4*page;
  void (*copy[])(unsigned char *,const unsigned char *)={copy8,copy16};
  for(size_t j=0;j<page;++j)src[j]=expected(j);
  copy_zero(NULL,NULL);
  copy_dynamic(NULL,NULL,0);
  unsigned checks=0;
  for(size_t w=0;w<2;++w){
    size_t n=w?16:8,offs[]={0,1,7,31,page-n-1,page-n};
    for(size_t a=0;a<6;++a)for(size_t b=0;b<6;++b){
      memset(dst,0xCE,page);
      copy[w](dst+offs[a],src+offs[b]);
      for(size_t j=0;j<page;++j){
        unsigned want=j>=offs[a]&&j-offs[a]<n?expected(offs[b]+j-offs[a]):0xCE;
        if(dst[j]!=want||src[j]!=expected(j))return 2;
      }
      ++checks;
    }
    for(unsigned swap=0;swap<2;++swap){
      for(size_t j=0;j<page;++j)dst[j]=expected(j);
      size_t a=swap?n:0,b=swap?0:n;
      copy[w](dst+a,dst+b); /* Disjoint access ranges in one array. */
      for(size_t j=0;j<page;++j)
        if(dst[j]!=expected(j>=a&&j-a<n?b+j-a:j))return 3;
      ++checks;
    }
  }
  for(size_t shift=0;shift<16;++shift)for(unsigned swap=0;swap<2;++swap){
    unsigned char want[32];
    for(size_t j=0;j<32;++j)dst[j]=want[j]=expected(j);
    size_t a=swap?shift:0,b=swap?0:shift;
    /* Defined sequential forward loop, not a memmove snapshot. */
    for(size_t j=0;j<16;++j)want[a+j]=want[b+j];
    copy_overlap(dst+a,dst+b);
    if(memcmp(dst,want,sizeof want))return 4;
    ++checks;
    for(size_t j=0;j<32;++j)dst[j]=expected(j);
    copy_proto_only(dst+a,dst+b);
    if(memcmp(dst,want,sizeof want))return 7;
    ++checks;
  }
  volatile unsigned char vol[8];
  _Atomic unsigned char atomic[8];
  for(size_t j=0;j<8;++j)vol[j]=expected(j);
  copy_vread(dst,vol);
  copy_awrite(atomic,src);
  for(size_t j=0;j<8;++j)if(dst[j]!=expected(j)||atomic[j]!=expected(j))return 5;
  if(munmap(map,6*page))return 6;
  printf("byte-copy cases: %u\n",checks);
  return 0;
}
