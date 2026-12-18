typedef union { int *i; const void *v; char *c; } U __attribute__((__transparent_union__));
union __attribute__((transparent_union)) N { int signed_value; unsigned unsigned_value; };
int f(U v, int bound);
int g(union N v);
