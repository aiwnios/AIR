typedef int Mark;

static int probe(int x) {
    goto start;

    [[maybe_unused]] spare: __attribute__((unused)) (void)0;
    [[maybe_unused]] Mark: __attribute__((unused)) ++x;
    return x;

    start: __attribute__((unused)) [[maybe_unused]] int local = 42;
    if (x == 0) goto Mark;
    return local;

    tail: __attribute__((unused))
}

int main(void) {
    return probe(0) != 1 || probe(1) != 42;
}
