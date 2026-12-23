/* Freestanding ELF ABI. Keep each exported symbol in its own archive
   member so an application can replace an individual function. */
#include <stddef.h>
int strcmp(const char *a,const char *b){
  const unsigned char *p=(const unsigned char*)a,*q=(const unsigned char*)b;
  while(*p&&*p==*q){++p;++q;}return (int)*p-(int)*q;
}
