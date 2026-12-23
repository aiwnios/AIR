/* Freestanding ELF ABI. Keep each exported symbol in its own archive
   member so an application can replace an individual function. */
#include <stddef.h>
int strncmp(const char *a,const char *b,size_t n){
  const unsigned char *p=(const unsigned char*)a,*q=(const unsigned char*)b;
  while(n--){unsigned x=*p++,y=*q++;if(!x||x!=y)return (int)x-(int)y;}return 0;
}
