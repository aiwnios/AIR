#include <assert.h>
#include <locale.h>

int compare(const char *, const char *);
int compare_n(const char *, const char *, unsigned long);
int compare_case(const char *, const char *);
int compare_case_n(const char *, const char *, unsigned long);
char *find_substring(const char *, const char *);
int compare_side(const char *(*)(void), unsigned char);
int compare_ordinary(const char *, const char *);
extern int (*compare_address)(const char *, const char *);
extern char *(*search_address)(const char *, const char *);

static unsigned calls;
static const char *source(void) {
    ++calls;
    return "abc";
}

int main(void) {
    char text[] = "hello World!";
    assert(setlocale(LC_ALL, "C"));
    assert(compare("", "") == 0);
    assert(compare("\xff", "\x7f") > 0);
    assert(compare_address("abc", "abd") < 0);
    assert(compare_n("abc", "abd", 0) == 0);
    assert(compare_n("abc", "abd", 2) == 0);
    assert(compare_n("abc", "abd", 1UL << 32) < 0);
    assert(compare_case("aBc", "AbC") == 0);
    assert(compare_case_n("world", "WORLD!", 5) == 0);
    assert(compare_case_n("abc", "ABD", 1UL << 32) < 0);
    assert(find_substring(text, "World") == text + 6);
    assert(find_substring(text, "") == text);
    assert(find_substring(text, "wrong") == 0);
    assert(search_address(text, "llo") == text + 2);
    assert(compare_side(source, 3) < 0 && calls == 1);
    assert(compare_ordinary("abc", "abd") == 73);
    assert(compare_ordinary("abc", "cba") == 41);
    return 0;
}
