struct Pair { int a,b; };
int f(struct Pair p) { if (p) return p.a; return p.b; }
