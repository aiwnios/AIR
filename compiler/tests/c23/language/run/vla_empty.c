int main(void) {
    volatile int count = 9;
    int a[count] = {};
    for (int i = 0; i < count; ++i) if (a[i]) return 1;
    return 0;
}
