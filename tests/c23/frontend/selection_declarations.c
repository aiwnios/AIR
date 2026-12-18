static int evaluations, cleaned;
static int tick(int value) { ++evaluations; return value; }
static void finish(int *value) { cleaned += *value; }

static int check(int n) {
    int x = 2;
    if (int x = tick(4)) {
        if (x != 4) return 1;
    } else return 2;
    if (int (*f)(int) = tick; f(0)) return 3;
    else if (f != tick) return 4;
    if (typedef int T; sizeof(T) != sizeof(int)) return 5;
    if (int a[n++] = {}; a[0]) return 6;
    if (n != 4 || x != 2) return 7;
    outer: switch (int value [[gnu::cleanup(finish)]] = tick(3); value) {
    case 3:
        if (cleaned) return 8;
        break outer;
    default: return 9;
    }
    if (cleaned != 3) return 10;
    for (int i = 0; i < 2; ++i)
        if (int value [[gnu::cleanup(finish)]] = tick(i + 5))
            continue;
    if (cleaned != 14 || evaluations != 5) return 11;
    switch (int a[n++] = {}; a[0]) {
    case 0: break;
    default: return 12;
    }
    return n != 5;
}
int main(void) { return check(3); }
