#include "u.h"
int f(U v, int bound) { return v.i ? *v.i + bound : bound; }
int g(union N v) { return v.signed_value; }
unsigned fb(union F v) { return v.i; }
unsigned long db(union D v) { return v.i; }
unsigned char bb(union B v) { return v.i; }
unsigned long hi(union W v) { return (unsigned long)(v.u >> 64); }
