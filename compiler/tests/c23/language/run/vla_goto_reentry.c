static volatile int n = 8195;

int main(void) {
    volatile unsigned char kept[n];
    kept[0] = 100;
    unsigned pass = 0;
again:
    /* C23 allows a label on a declaration. Each backward jump exits both
       VLA lifetimes even though the outer compound statement stays live. */
    volatile unsigned char first[n];
    if (++pass == 128) return kept[0] != 100;
    first[n-1] = 7;
    volatile unsigned char second[n];
    second[n-1] = 9;
    if (first[n-1] != 7 || second[n-1] != 9) return 1;
    goto again;
}
