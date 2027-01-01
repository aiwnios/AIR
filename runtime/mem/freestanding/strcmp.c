/* Freestanding ELF ABI. Keep each exported symbol in its own archive member. */
/* Shared baseline kernel, without dynamic CPU state. */
extern int air_scalar_strcmp(const char *,const char *);
int strcmp(const char *a,const char *b){return air_scalar_strcmp(a,b);}
