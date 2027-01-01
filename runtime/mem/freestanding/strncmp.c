/* Freestanding ELF ABI. Keep each exported symbol in its own archive member. */
/* Shared baseline kernel, without dynamic CPU state. */
#include <stddef.h>
extern int air_scalar_strncmp(const char *,const char *,size_t);
int strncmp(const char *a,const char *b,size_t n){return air_scalar_strncmp(a,b,n);}
