int main(void) {
    char c[2] = { "ab" "c"[2], 0 };
    char a[3] = { "ok", };
    const char *ptr = {"abc" + 1};
    return c[0] != 'c' || c[1] || ptr[0] != 'b' || a[2];
}
