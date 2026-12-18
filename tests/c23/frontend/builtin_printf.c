#if !__has_builtin(__builtin_printf)
#error "the explicit printf builtin is not available"
#endif

static const char format[] = "%s %d %.2f %ld\n";
int main(void) {
    signed char count = 7;
    float value = 2.5f;
    if (__builtin_printf(format, "call", count++, value, 123456789L)
        != (int)sizeof("call 7 2.50 123456789") || count != 8)
        return 1;
    int (*emit)(const char *, ...) = __builtin_printf;
    return emit("%s=%d\n", "indirect", count) != (int)sizeof("indirect=8");
}
