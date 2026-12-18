static int cells[2][3] = { {1, 2, 3}, {4, 5, 6} };

static int gnu_inferred(void) {
    __auto_type p = *({ int n = 3; (int (*)[2][n])&cells; });
    return p[1][0] != 4 || sizeof p[1] != sizeof cells[1];
}
static int c23_inferred(void) {
    auto p = *({ int n = 3; (int (*)[2][n])&cells; });
    return p[1][0] != 4 || sizeof p[1] != sizeof cells[1];
}
static void *change_bound(int *n) { *n = 9; return cells; }
static int explicit_declarator(void) {
    int n = 3;
    int (*p)[n] = change_bound(&n);
    __auto_type copy = p;
    return n != 9 || sizeof *p != sizeof cells[0] || sizeof *copy != sizeof cells[0];
}
int main(void) {
    return gnu_inferred() ? 1 : c23_inferred() ? 2 : explicit_declarator() ? 3 : 0;
}
