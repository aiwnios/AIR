static volatile int n = 8201;

int main(void) {
    for (volatile char outer[n], *p = outer; p == outer; p++) {
        outer[n-1] = 15;
        for (int j = 0; j < 2048; ++j) {
            switch (j & 1) {
            case 0: {
                volatile char first[n];
                first[0] = 7;
                if (first[0] != 7) return 1;
                continue;  /* exits the switch and both inner blocks */
            }
            default: {
                volatile char second[n];
                second[n-1] = 11;
                if (second[n-1] != 11) return 2;
                break;     /* exits only this switch */
            }
            }
        }
        int j = 0;
        do {
            volatile char third[n];
            third[0] = 1;
            if (j++ < 2048) continue;  /* jumps to the do/while test */
            if (third[0] != 1) return 3;
            break;
        } while (1);
        if (outer[n-1] != 15) return 4;
        break;             /* exits even the for initializer's scope */
    }
    return 0;
}
