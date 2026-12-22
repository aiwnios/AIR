#include <setjmp.h>

static volatile int effects;
static jmp_buf continuation;

int branch_probe(int x) {
    if (x == 7) return 19;
    return 23;
}

static int scalar_truth(double x, const void *p) {
    if (x < 0 && p) return 3;
    if (x) return 5;
    return 7;
}

static int loop_values(int n) {
    int sum = 0;
    for (int i = 0; i < n; ++i) {
        int term = (i & 1) ? i + 3 : i - 2;
        if (term < 0) continue;
        switch (term) {
        case 0: sum += 11; break;
        case 2: sum += 13; break;
        case 4: sum += 17; break;
        case 6: sum += 19; break;
        }
        if (sum > 30) return sum;
    }
    return sum;
}

static int target(int x) {
    if (x == 1) goto alternate;
    if (x == 2) goto *&&alternate;
    if (x == 3) __asm__ goto ("jmp %l[alternate]" : : : : alternate);
    if (x == 4) return 11;
    return 17;
alternate:
    return 13;
}

static void record_exit(int *p) { effects += *p; }
static int exiting(int x) {
    int a [[gnu::cleanup(record_exit)]] = 3;
    if (x) {
        int b [[gnu::cleanup(record_exit)]] = 7;
        return b;
    }
    return 5;
}

static int reentered(void) {
    if (setjmp(continuation) == 0) longjmp(continuation, 1);
    return 9;
}

int main(void) {
    int n = 0;
    volatile double nan = __builtin_nan("");
    if (branch_probe(7)!=19 || branch_probe(-1)!=23) return 1;
    if (scalar_truth(-1.0,&n)!=3 || scalar_truth(-1.0,0)!=5 ||
        scalar_truth(nan,&n)!=5 || scalar_truth(-0.0,&n)!=7) return 2;
    if (loop_values(0)!=0 || loop_values(4)!=47) return 3;
    if (target(0)!=17 || target(1)!=13 || target(2)!=13 ||
        target(3)!=13 || target(4)!=11) return 4;
    if (exiting(0)!=5 || effects!=3 || exiting(1)!=7 || effects!=13) return 5;
    if (reentered()!=9) return 6;
    return 0;
}
