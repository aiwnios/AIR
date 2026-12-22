static int *observed;
static int observe(int *p) {
    observed = p;
    return 17;
}

static void probe(int row, int data[observe((int[2]){2*row, 3*row})],
                  int [++row], int *out) {
    *out = (row == 7) && (observed[0] == 12) && (observed[1] == 18);
    (void)data;
}

static int no_result_needed(int n, int *out) {
    if (n > 0) *out += n;
    else *out = 0;
    // The calling expression statement discards the result.
}

int main(void) {
    int data[17] = {};
    int checks = 0;
    probe(6, data, data, &checks);
    no_result_needed(3, &checks);
    return checks != 4;
}
