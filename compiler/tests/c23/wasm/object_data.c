/* Static data in a Wasm object: scalars, an array and a string literal. */
long g = 7;
long table[3] = {10, 20, 30};
long get(void) { return g; }
long sum(void) { return table[0] + table[1] + table[2]; }
long first(void) { return "abc"[1]; }
long touch(void) { g += 5; table[1] += 2; return g + table[1]; }
/* Pointer initializers exercise reloc.DATA. */
long *gp = &g;
const char *msg = "hi";
long read_g(void) { return *gp; }
long first_msg(void) { return msg[0]; }
