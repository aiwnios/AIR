/* Empty ranges are labels, not dispatch edges. Avoid constant folding the
   dynamic switch so the modular interval check and widths are exercised. */
static int scan(int x) {
    switch (x) {
    case -9 ... -12:
        return 1;
    case -4 ... 7:
        return 2;
    case 9 ... 9:
        return 3;
    default:
        return 4;
    }
}
static int fall(int x) {
    int n = 0;
    switch (x) {
    case 1:
        n = 1;
    case 11 ... 10:
        return n + 1;
    default:
        return 3;
    }
}
static int narrow(unsigned char x) {
    switch (x) {
    case -4 ... 2:
        return 1;
    case 253 ... 260:
        return 2;
    case 300 ... 310:
        return 3;
    default:
        return 4;
    }
}
static int precise(unsigned _BitInt(7) x) {
    switch (x) {
    case 125 ... 126:
        return 1;
    case -1:
        return 2;
    default:
        return 3;
    }
}
#define SUN (1ULL << 63)
static int cross_sign(unsigned long long x) {
    switch (x) {
    case SUN - 2 ... SUN + 5:
        return 1;
    case 5 ... 4:
        return 2;
    default:
        return 3;
    }
}
#define WIDE ((__int128) 1 << 100)
static int wide(__int128 x) {
    switch (x) {
    case -WIDE - 10 ... -WIDE + 20:
        return 1;
    case WIDE:
        return 2;
    case 2 * WIDE:
        return 3;
    case 6 * WIDE ... 9 * WIDE + 7:
        return 4;
    default:
        return 5;
    }
}
int main(void) {
    if (scan(-9) != 4 || scan(-12) != 4 || scan(-4) != 2 ||
        scan(7) != 2 || scan(8) != 4 || scan(9) != 3)
        return 1;
    if (fall(1) != 2 || fall(10) != 3 || fall(11) != 3)
        return 2;
    if (narrow(0) != 1 || narrow(2) != 1 || narrow(3) != 4 ||
        narrow(252) != 4 || narrow(253) != 2 || narrow(255) != 2)
        return 3;
    if (precise(0) != 3 || precise(124) != 3 || precise(125) != 1 ||
        precise(126) != 1 || precise(127) != 2)
        return 4;
    if (cross_sign(SUN-3) != 3 || cross_sign(SUN-2) != 1 ||
        cross_sign(SUN+5) != 1 || cross_sign(SUN+6) != 3 || cross_sign(5) != 3)
        return 5;
    if (wide(-WIDE-11) != 5 || wide(-WIDE-10) != 1 ||
        wide(-WIDE+20) != 1 || wide(-WIDE+21) != 5 ||
        wide(WIDE) != 2 || wide(2*WIDE) != 3 ||
        wide(6*WIDE) != 4 || wide(9*WIDE+7) != 4 || wide(9*WIDE+8) != 5)
        return 6;
    switch (172) {
    case 180 ... 50:
        return 7;
    case 100 ... 200:
        return 0;
    }
    return 8;
}
