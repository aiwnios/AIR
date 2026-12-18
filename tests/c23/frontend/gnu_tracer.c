static volatile unsigned touched;
static volatile unsigned copied;
static void bump(unsigned n){ touched+=n; }
static unsigned dynamic_tail(unsigned n){ copied++; return n+17u; }
unsigned traced(unsigned flag, unsigned x) {
    if(flag) bump(7); else bump(11);
    return x^19u;
}
unsigned fallback(unsigned flag, unsigned x) {
    if(flag) bump(13);
    return dynamic_tail(x);
}
int main(void) {
    if(traced(0,20)!=(20u^19u)||touched!=11)return 1;
    if(traced(1,21)!=(21u^19u)||touched!=18)return 2;
    if(fallback(0,42)!=59||copied!=1||touched!=18)return 3;
    if(fallback(1,43)!=60||copied!=2||touched!=31)return 4;
    return 0;
}
