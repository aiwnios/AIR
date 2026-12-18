static int read(int n, int (*p)[n], int i) { return p[1][i]; }
int main(void) {
    int table[2][4] = {[1][3] = 31}; volatile int i = 3;
    return read(4, table, i) != 31;
}
