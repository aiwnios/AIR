#define LONG_MAX 9223372036854775807L
#define LONG_MIN (-LONG_MAX-1)
#define ULLONG_MAX (0ULL-1)

static volatile int selected, evaluations, cleaned;
static int selector(void) { evaluations++; return selected; }
static void note_exit(int *x) { cleaned += *x; }

static int dense(void) {
    switch (selector()) {
    case 3: return 19;
    case -1: return 17;
    case 4: return 23;
    case -3: return 29;
    case -2: return 31;
    case 1: return 37;
    case 0: return 41;
    default: return 43;
    }
}

static int sparse(long x) {
    int result = 1;
    switch (x) {
    case -123:
        result++;
        /* fall through, even though the next label has no dispatch edge */
    case 11 ... 10: result += 5; break;
    case -85 ... 5: return 7;
    case LONG_MAX: return 11;
    case LONG_MIN: return 13;
    case 10001: return 17;
    }
    return result;
}

#define U (1ULL << 63)
static int unsigned_full(unsigned long long x) {
    switch (x) {
    case U - 4 ... U + 8: return 3;
    case U + 9 ... ULLONG_MAX - 1: return 5;
    case 7 ... U - 5: return 11;
    case 0 ... 6: return 7;
    case ULLONG_MAX: return 13;
    }
    return 17;
}

static int precise(_BitInt(7) x) {
    switch (x) {
    case -64: return 2;
    case -52 ... -22: return 3;
    case -18: return 5;
    case -3 ... 5: return 7;
    case 63: return 11;
    default: return 13;
    }
}

static int edges(int x, int early) {
    if (early == 1) goto local;
    if (early == 2) goto *&&local;
    if (early == 3) __asm__ goto ("jmp %l[local]" : : : : local);
    switch (x) {
    case 0: return 13;
    case 10: break;
    case 20: local: return 17;
    case 30: return 23;
    case 40: return 29;
    default: return 31;
    }
    return 37;
}

static int with_cleanup(int x) {
    switch (x) {
    case 1: { int n __attribute__((__cleanup__(note_exit))) = 19; return n; }
    case 2: return 23;
    case 3: return 25;
    case 4: return 33;
    }
    return 31;
}

int main(void) {
    const int expected[] = {43,29,31,17,41,37,43,19,23,43};
    for (int i = -4; i <= 5; i++) {
        selected = i;
        if (dense() != expected[i+4] || evaluations != i+5) return 1;
    }
    if (sparse(LONG_MIN)!=13 || sparse(LONG_MAX)!=11 || sparse(-123)!=7 ||
        sparse(-86)!=1 || sparse(-85)!=7 || sparse(5)!=7 || sparse(6)!=1 ||
        sparse(10)!=1 || sparse(10001)!=17)
        return 2;
    if (unsigned_full(0)!=7 || unsigned_full(6)!=7 || unsigned_full(7)!=11 ||
        unsigned_full(U-5)!=11 || unsigned_full(U-4)!=3 || unsigned_full(U)!=3 ||
        unsigned_full(U+8)!=3 || unsigned_full(U+9)!=5 ||
        unsigned_full(ULLONG_MAX-1)!=5 || unsigned_full(ULLONG_MAX)!=13)
        return 3;
    if (precise(-64)!=2 || precise(-63)!=13 || precise(-52)!=3 ||
        precise(-22)!=3 || precise(-21)!=13 || precise(-18)!=5 ||
        precise(-3)!=7 || precise(5)!=7 || precise(6)!=13 || precise(63)!=11)
        return 4;
    if (edges(0,0)!=13 || edges(10,0)!=37 || edges(20,0)!=17 ||
        edges(0,1)!=17 || edges(0,2)!=17 || edges(0,3)!=17 ||
        edges(30,0)!=23 || edges(40,0)!=29 || edges(50,0)!=31)
        return 5;
    if (with_cleanup(1)!=19 || cleaned!=19 || with_cleanup(4)!=33 ||
        with_cleanup(5)!=31 || cleaned!=19)
        return 6;
    return 0;
}
