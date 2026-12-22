extern int unavailable(void);
static volatile int n;
enum mode { NONE=0, ACTIVE=2, OTHER=3 };
static inline enum mode stub(int ignored) { return NONE; }
static inline enum mode active(void) { return ACTIVE; }
int main(void) {
    if (stub(++n) == ACTIVE || OTHER == stub(++n)) return unavailable();
    if (stub(++n) != NONE || NONE != stub(++n)) return unavailable();
    /* Nonzero alone cannot distinguish ACTIVE from OTHER. */
    if (active() == OTHER || active() != ACTIVE) return 1;
    return n != 4;
}
