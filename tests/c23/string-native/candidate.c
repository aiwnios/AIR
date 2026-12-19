/* Compile without libc headers to exercise the builtin declarations. */
#if !__has_builtin(__builtin_strcmp) || !__has_builtin(__builtin_strncmp) || \
    !__has_builtin(__builtin_strcasecmp) || !__has_builtin(__builtin_strncasecmp) || \
    !__has_builtin(__builtin_strstr) || !__has_builtin(__builtin_strlen)
#error missing string builtin advertisement
#endif
#if __has_builtin(__builtin_strtok_r) || __has_builtin(__builtin_strncmp_fake)
#error false string builtin advertisement
#endif

_Static_assert(_Generic(&__builtin_strcmp, int (*)(const char*, const char*): 1, default: 0));
_Static_assert(_Generic(&__builtin_strncmp, int (*)(const char*, const char*, unsigned long): 1, default: 0));
_Static_assert(_Generic(&__builtin_strcasecmp, int (*)(const char*, const char*): 1, default: 0));
_Static_assert(_Generic(&__builtin_strncasecmp, int (*)(const char*, const char*, unsigned long): 1, default: 0));
_Static_assert(_Generic(__builtin_strstr("abc", "b"), char*: 1, default: 0));
_Static_assert(_Generic(__builtin_strlen("abc"), unsigned long: 1, default: 0));

int compare(const char *a, const char *b) { return __builtin_strcmp(a, b); }
int compare_n(const char *a, const char *b, unsigned long n) { return __builtin_strncmp(a, b, n); }
int compare_case(const char *a, const char *b) { return __builtin_strcasecmp(a, b); }
int compare_case_n(const char *a, const char *b, unsigned long n) { return __builtin_strncasecmp(a, b, n); }
char *find_substring(const char *a, const char *b) { return __builtin_strstr(a, b); }

int (*compare_address)(const char*, const char*) = &__builtin_strcmp;
char *(*search_address)(const char*, const char*) = __builtin_strstr;

int compare_side(const char *(*source)(void), unsigned char n) {
    return __builtin_strncmp(source(), "abz", n);
}

/* An ordinary C declaration can name some other assembly symbol. */
static int strncmp(const char *a, const char *b, unsigned long n) __asm__("my_private_compare");
static int strncmp(const char *a, const char *b, unsigned long n) {
    return a[0] == b[0] ? 73 : (int)n;
}
int compare_ordinary(const char *a, const char *b) { return strncmp(a, b, 41); }
