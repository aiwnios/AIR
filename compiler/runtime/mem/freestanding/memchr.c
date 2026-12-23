/* Freestanding ELF ABI. Keep each exported symbol in its own archive
   member so an application can replace an individual function. */
#include <stddef.h>
void *memchr(const void *s,int c,size_t n){
  const unsigned char *p=s;
  while(n--){if(*p==(unsigned char)c)return (void*)p;++p;}return NULL;
}
