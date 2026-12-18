#if defined(EXPECT_ALL) && (!__has_builtin(__builtin_FILE) ||     !__has_builtin(__builtin_FILE_NAME) || !__has_builtin(__builtin_FUNCTION) ||     !__has_builtin(__builtin_LINE) || !__has_builtin(__builtin_COLUMN))
#error missing source-location builtin
#endif
#ifndef __FILE_NAME__
#error missing file-name macro
#endif

#define HERE() __builtin_LINE()
#define AT_COLUMN() __builtin_COLUMN()
#define ID(x) x
#define FUNCTION() __builtin_FUNCTION()

#line 120 "/virtual/test/input-source.c"
_Static_assert(HERE() == 120, "line at macro use");
#if __has_builtin(__builtin_COLUMN)
_Static_assert(AT_COLUMN() == 26, "column at macro use");
_Static_assert(__builtin_COLUMN() == 16, "direct token column");
_Static_assert(ID(__builtin_COLUMN()) == 37, "column of outer macro end");
#line 140 "/virtual/test/input-source.c"
_Static_assert(HERE(
) == 141, "line of outer macro end");
#endif

static const char *file = __builtin_FILE();
static const char *file_macro = __FILE__;
static const char *basename = __FILE_NAME__;
static const char *no_function = FUNCTION();
#if __has_builtin(__builtin_FILE_NAME)
static const char *basename_builtin = __builtin_FILE_NAME();
#endif

static int equal(const char *a, const char *b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}
static const char *where(void) { return FUNCTION(); }
int main(void) {
    if (!equal(file, "final/full.c") || !equal(file, file_macro) ||
        !equal(basename, "final-base.c") || !equal(no_function, "") ||
        !equal(where(), "where")) return 1;
#if __has_builtin(__builtin_FILE_NAME)
    if (!equal(basename_builtin, basename)) return 2;
#endif
    return 0;
}
