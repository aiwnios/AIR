int main(void) {
    volatile int value = 0;
    goto set;
    set: int x = 13;
    value = x;
    { end: }
    return value != 13;
}
