/* A direct call on s390x must branch to the callee, not load the first eight
 * bytes of its code as if the symbol were a JIT pointer cell. */
int g(void) { return 5; }
int main(void) { return g(); }
