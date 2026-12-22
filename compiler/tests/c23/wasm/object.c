/* Relocatable Wasm object fixture: frames and direct calls, no static data,
 * function pointers or WASI start (the object path's v1 subset). */
long add3(long a, long b, long c) { return a + b + c; }
long twice(long x) { return add3(x, x, x); }
long quad(long x) { return twice(twice(x)); }
