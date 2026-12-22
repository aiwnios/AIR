/* Exercise an address used directly, as static data, and as a same-section
   difference. No ordering or equality across optimization modes is assumed. */
static int computed(int index) {
    static void *const labels[] = { &&left, &&right };
    void *volatile address = labels[index];
    goto *address;
    left: return 17;
    right: return 29;
}

static int relative(int index) {
    static const long delta[] = { 0, &&right - &&left };
    void *volatile target = &&left + delta[index];
    goto *target;
    left: return 19;
    right: return 31;
}

#define MULTIPLY(n) ({ __label__ done; int p = 2; goto done; p = 300; done: p*(n); })

static int local(int mode) {
    int a = MULTIPLY(4);
    int b = MULTIPLY(7);
    void *volatile seen = ({ __label__ here; here: &&here; });
    if (!seen) return 1;
    int k = ({ if (mode) goto outer; a+b; });
    return k;
    outer: return 9;
}

static long precision(int idx, long double x) {
    static void *const labels[] = { &&lo, &&hi };
    goto *labels[idx];
    lo: return (long)(x+1.0L);
    hi: return (long)(x+2.0L);
}

/* Each indirect edge must see the latest values of both private slots. */
__attribute__((noinline)) long dispatch(const unsigned char *pc, long value) {
    static void *const targets[] = { &&stop, &&add, &&twice };
    goto *targets[*pc++];
add:
    value += 3;
    goto *targets[*pc++];
twice:
    value *= 2;
    goto *targets[*pc++];
stop:
    return value;
}

/* Other locals in the same function can still escape or be volatile. */
static __attribute__((noinline)) void bump(long *p) { *p += 7; }

static long mixed(unsigned index, long value) {
    static void *const targets[] = { &&done, &&update };
    volatile long seen = 1;
    long saved = value;
    goto *targets[index];
update:
    bump(&saved);
    seen = 2;
    value += 3;
    goto *targets[0];
done:
    return saved + seen + value;
}

int main(void) {
    if (computed(0) != 17 || computed(1) != 29) return 1;
    if (relative(0) != 19 || relative(1) != 31) return 2;
    if (local(0) != 22 || local(1) != 9) return 3;
    if (precision(0,4.0L) != 5 || precision(1,4.0L) != 6) return 4;
    static const unsigned char code[] = { 1, 2, 1, 2, 2, 0 };
    if (dispatch(code, 1) != 44 || dispatch(code + 5, -1) != -1) return 5;
    if (mixed(0, 5) != 11 || mixed(1, 5) != 22) return 6;
    return 0;
}
