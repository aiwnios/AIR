#include "u.h"
int f(U v, int bound) { return v.i ? *v.i + bound : bound; }
int g(union N v) { return v.signed_value; }
