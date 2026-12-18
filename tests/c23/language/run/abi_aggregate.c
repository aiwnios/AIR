struct Pair { long x; double y; };
static struct Pair bump(struct Pair p, int i) { p.x += i; p.y *= 2; return p; }
int main(void) {
    volatile int n = 7;
    struct Pair p = {3, 2.5};
    p = bump(p,n); return p.x != 10 || p.y != 5.0;
}
