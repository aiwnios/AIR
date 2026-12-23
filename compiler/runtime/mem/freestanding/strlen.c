/* Freestanding ELF ABI. Keep each exported symbol in its own archive
   member so an application can replace an individual function. */
#include <stddef.h>
/* A freestanding buffer needs no readable padding on either side.
   In particular don't copy libc's align-down vector scan for this ABI. */
size_t strlen(const char *s){const char *p=s;while(*p)++p;return (size_t)(p-s);}
