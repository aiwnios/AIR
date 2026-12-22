struct box { int tag; long data; };

int loop_invariant(unsigned n) {
    struct box b;
    unsigned sum = 0;
    for (unsigned i = 0; i < n; ++i)
        sum += ((unsigned long)&b.data >> 3) & 7;
    return sum == n * (((unsigned long)&b.data >> 3) & 7);
}

static volatile unsigned observed;
static unsigned sample_call(void) { return observed; }

unsigned observed_loop(unsigned n) {
    unsigned sum = 0;
    while (n--) sum += sample_call();
    return sum;
}

int main(void) {
    observed = 7;
    if (!loop_invariant(0) || !loop_invariant(13)) return 1;
    if (observed_loop(13) != 91) return 2;
    return 0;
}
