/* Freestanding ELF ABI. Keep each exported symbol in its own archive
   member so an application can replace an individual function. */
#include <stddef.h>
extern void *air_cosmo_memcpy(void *,const void *,size_t);
void *memcpy(void *d,const void *s,size_t n){return air_cosmo_memcpy(d,s,n);}
