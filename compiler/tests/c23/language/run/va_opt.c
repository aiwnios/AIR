#define SUM(x, ...) ((x) __VA_OPT__(+ (__VA_ARGS__)))
#define EMPTY
int main(void) {
    volatile int n = 5;
    return SUM(n) != 5 || SUM(n, EMPTY) != 5 || SUM(n, 2 * 3) != 11;
}
