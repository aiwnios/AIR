extern int unavailable(void);
static volatile int n;
static inline _Bool no(int unused) { return 0; }
static inline unsigned char off(void) { return (unsigned char)256; }
static inline int also_off(void) { return off() || no(++n); }
static inline int yes(int unused) { return 2; }
static inline int narrowing(void) { return 256; }
static inline int recurse(int k) { return k ? recurse(k - 1) : 1; }
__attribute__((weak)) int replaceable(void) { return 0; }
static volatile int guards;
static inline int guarded(void) {
    if ((++guards,1)) return 0;
    return guards;
}
static inline int dynamic_guard(int x) {
    if(x) return 1;
    return 0;
}
static int guarded_local(void) {
    int selected = guarded();
    if(selected) return unavailable();
    return guards!=1 || !dynamic_guard(1) || dynamic_guard(0);
}
static int local(int arg) {
    int a, b=0;
    a=no(++n);
    if(off()) b=1;
    if(arg) b=off();
    if(a||b) return unavailable();
    return 0;
}
static void mutate(int *p) { *p=1; }
static int changed(int arg) {
    int a=0, b=0, c=0;
    mutate(&a);
    if(arg)b=1;
    asm volatile("movl $1, %0" : "=r"(c));
    return a && b && c;
}
static int alternate(int go) {
    int a=0;
    if(go)goto changed;
    if(no(0)) { changed:a=1; }
    return a;
}
static int skipped(int go) {
    int a=9;
    if(go)goto check;
    a=0;
check:
    return a;
}
static int compound(int arg){
    int x=1; x-=1; if(x) return 1;
    int y=1; y^=1; if(y) return 2;
    int z=2; z/=3; if(z) return 3;
    int w=arg; w&=0; if(w) return unavailable();
    return 0;
}
static int overwrite_param(int arg){
    arg&=0; if(arg) return unavailable();
    return 0;
}
static int prior_read(int x){
    int saved=!!x;
    x&=0;
    return saved&&!x;
}
static int mask_effect(int x){
    int a=x;
    a&=(++n,0);
    return a;
}
/* A caller with inline assembly can still skip an entire private function
   when a plain call to it lies in an unevaluated operand. */
static inline int unreachable_helper(int x){
    asm volatile("nop; nop"::"r"(x));
    return unavailable();
}
static int opaque_caller(int x){
    asm volatile("nop"::"r"(x));
    if(no(x) && !unreachable_helper(x))return 1;
    return 0;
}
int main(void) {
    if(opaque_caller(3)||compound(19)||overwrite_param(27)||!prior_read(9)||prior_read(0)||mask_effect(9))return 1;
    if(no(++n) || off() || also_off()) return unavailable();
    if(!yes(++n)) return unavailable();
    if((unsigned char)narrowing()) return 1;
    if(0 & ++n) return unavailable();
    if(!(++n | 128)) return unavailable();
    switch(no(++n)) {
    case 0: break;
    default: return unavailable();
    }
    switch(++n & 0) { case 8: return unavailable(); }
    return guarded_local() || local(1) || n!=9 || !changed(1) || changed(0) || !alternate(1) || alternate(0) || skipped(1)!=9 || skipped(0) || !recurse(1) || !replaceable();
}
